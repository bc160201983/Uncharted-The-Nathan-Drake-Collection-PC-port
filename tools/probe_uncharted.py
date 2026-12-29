"""Prepare and run Uncharted: The Nathan Drake Collection on the local runtime.

The launcher (launcher/uncharted_launcher.pyw) starts this with --boot --seconds 0. Its
environment carries the options: UNCHARTED_DIAGNOSTICS=1 turns on the measurement logging and
live trigger files (off by default: the 5 s statistics hitched HDDs/external drives, #467/#458),
GOW3_VBLANK_HZ=0 unlocks the frame rate (480 Hz vblank, menu limit).
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
import shutil
import struct

ROOT = Path(__file__).resolve().parent.parent


def analysis_dir():
    """Where logs, builds and per-game outputs go. RecompLauncher passes RECOMPLAUNCHER_DATA so
    everything it must preserve/back up lives in the game's data folder; normal starts keep
    using <port>/analysis exactly as before."""
    data = os.environ.get("RECOMPLAUNCHER_DATA")
    return Path(data) / "analysis" if data else ROOT / "analysis"


# Code patches, applied to the linked image by byte pattern (hex, "??" = any byte). A patch lists
# variants (description, [(pattern, offset in pattern, original bytes, replacement bytes), ...]):
# the first variant whose pattern occurs exactly once is applied. The variants cover the game
# versions 1.00 and 1.02 (the update recompiled all three executables). A variant can also make
# several changes, all or none: (pattern, [(offset, original bytes, replacement bytes), ...]).
def pattern_regex(text):
    import re
    text = text.replace(" ", "")
    return re.compile(b"".join(b"." if text[i:i + 2] == "??" else re.escape(bytes.fromhex(text[i:i + 2]))
                               for i in range(0, len(text), 2)), re.S)


# The wait for a frame's GPU end-of-pipe stamp gives up after 2.0 s (vucomiss [2.0f]; ja). On PC
# the command processor can pause that long (shader compilation, readbacks), never on a PS4.
# 1.00 then asserts m_gfxEopTick of frame N-3 in FrameBegin (fg-draw-mgr.cpp:234; U1 0x3fd816);
# 1.02 halts right there (int 0x41; U1 0x4fdf96). NOP the `ja` that leaves the loop on timeout.
# The three games have the same loop; only the rip-relative offset of the 2.0f differs.
GPU_WAIT_PATCH = ("wait for GPU frame completion without the 2 s timeout", [
    ("c5f258c0 c5f82e05 ???????? 7739 f390 beffffffff", 12, bytes.fromhex("7739"), bytes.fromhex("9090")),
    ("c5f258c0 c5f82e05 ???????? 7710 f390 498b00", 12, bytes.fromhex("7710"), bytes.fromhex("9090")),
])
EBOOT_PATCHES = [
    GPU_WAIT_PATCH,
    # Silent sound effects (footsteps, gunfire, ambience; music and speech fine): the sound config
    # loader (biglib audio acm 0x515a50) opens reverbs/mixers/environments/prototypes.txt through
    # the sound file callback 0x8ef80 with flag 1, which `testb $5,%cl` at 0x8f1da turns into O_CREAT.
    # Our Fios2 rejects READ|CREAT on read-only /app0 with SCE_FIOS_ERROR_READ_ONLY (0x80820015,
    # mapped to EROFS 0x1e) before any kernel call, so no sound prototypes load and every effect
    # request resolves to nothing. Test bit 2 only: a read request opens read-only. (1.00 and 1.02)
    ("sound config files open read-only (no O_CREAT on /app0)", [
        ("4a8d542b14f6c1050f95c00fb6c0c1e0068db000020000f6c106", 5,
         bytes.fromhex("f6c105"), bytes.fromhex("f6c104")),
    ]),
]

# Uncharted 2's player torch aims with the camera. The torch update (Flashlight Active
# 0x69a190) aims the light along the torch joint (camera mode 9: the camera's horizontal forward,
# 0x69afbd), and then, every frame, the player light (record 0 of the light table 0x1157760) is
# re-aimed: target = pos + dir * K, dir = the camera's forward vector (0x104e820 + 0x270),
# pos = target - dir * K (function 0x698b50 and a copy inlined next to UpdatePadLightBar,
# 0x3fd78d). Turn the camera to face Nate and the light falls on the wall behind him. Skip both
# re-aims and take the joint path in every camera mode: the light follows the torch, like the
# beam drawn from it. Optional (UNCHARTED_TORCH_FORWARD=0 keeps the original); 1.02 only (1.00
# lays this code out differently).
TORCH_FORWARD_PATCHES = [
    ("Uncharted 2 torch: no re-aim along the camera (frame update copy)", [
        ("488d05cc9fd500 8b4850 84c9 7440 8a50", 12, bytes.fromhex("7440"), bytes.fromhex("eb40")),
    ]),
    ("Uncharted 2 torch: no re-aim along the camera (flashlight.cpp)", [
        ("488d0509ecab00 8b4850 84c9 7440 8a50", 12, bytes.fromhex("7440"), bytes.fromhex("eb40")),
    ]),
    ("Uncharted 2 torch: aimed by its joint in every camera mode", [
        ("833df040de0009 0f8534010000 4885c00f842b010000", 7,
         bytes.fromhex("0f8534010000"), bytes.fromhex("90e934010000")),
    ]),
]

# Idle job workers sleep (all three games, 1.02). The engine's 6 NdJobWorkerThreads spin on their
# job queues with `pause` unless the job manager's sleep flag (byte +0x59, set by its own
# SetSleepMode, U3 0xd96440) is on; with it on, an idle worker waits on the manager's condition
# variable after 1000 spins (10 ms timeout) and every job submission broadcasts to wake them. On
# the PS4 each worker owns a core and the flag stays off; on a 4-core PC the six spinning workers
# took 390% of 400% CPU (GPU command thread 5%, title screen 19-27 FPS on an RTX 5080). Treat the
# flag as on in the worker loop, its re-check before waiting, and the submit path.
# Another retail 1.02 build (EP9000-CUSA02344, found by currantsforeyes, Supermedo/uncharted_pc
# #346) has the same three sites with other registers: the re-check loads the manager through r13
# instead of r15, and the submit path tests rdi and jumps with a short je; its worker loop is the
# same. Each site takes whichever form matches. UNCHARTED_JOB_SLEEP=0 keeps the original.
JOB_SLEEP_PATCHES = [
    ("idle job workers sleep (worker loop)", [
        ("4d8d7001 807f5900 74?? 4981f8e8030000 7c??", 8, bytes.fromhex("74"), bytes.fromhex("9090")),
    ]),
    ("idle job workers sleep (re-check before waiting)", [
        ("498b07 80785900 74?? 4889c7 4883ef80", 7, bytes.fromhex("74"), bytes.fromhex("9090")),
        ("498b4500 80785900 74?? 4889c7 4883ef80", 8, bytes.fromhex("74"), bytes.fromhex("9090")),
    ]),
    ("idle job workers sleep (job submission wakes them)", [
        ("80785900 0f84????0000 4883c060", 4, bytes.fromhex("0f84"), bytes.fromhex("660f1f440000")),
        ("807f5900 74?? 4883c760 beffffffff", 4, bytes.fromhex("74"), bytes.fromhex("9090")),
    ]),
]

# The games' own Options > Controls > Aiming > Sensitivity (1.02): a 10-notch slider from 0 to 1.0
# with 0.5 in the middle (setting 0x1abac2d6; Reset Defaults sets 0.32). The aim speed is mixed
# linearly from two tuning values by it, and the aiming code asserts it is at most 1 ("sensitivity
# <= 1.0f"). Mouse aiming goes through the stick there, so the game's aim speed caps it: lift the
# check and raise the slider's top. The value is a float in the save file, read with or without
# this. UNCHARTED_AIM_RANGE=0 keeps the original sliders.
AIM_RANGE_PATCHES = {
    # Uncharted 1: the check at 0x276308; the slider (0x1453e4) holds steps, min, mid and max at
    # +0x20..+0x2c and gets mid 2.5, max 5.0: a notch is 0.5, the second one the old maximum.
    "eboot.bin": [
        ("Uncharted 1 aim sensitivity above 1 (aim speed range check)", [
            ("c5f82e05 ???????? 763d c5fa1145f4", 8, bytes.fromhex("763d"), bytes.fromhex("eb3d")),
        ]),
        ("Uncharted 1 aim sensitivity slider up to 10", [
            ("488d0dd5738000 48894818 48c740200a000000 48b9 0000003f0000803f 48894828", 21,
             bytes.fromhex("0000003f0000803f"), bytes.fromhex("0000a04000002041")),
        ]),
    ],
    # Uncharted 2: the check in 0x719d80; the slider item (0x5d25b1) takes its max from a constant
    # (mid = max / 2): point it at a 5.0, so a notch is 0.5 and the second one the old maximum.
    "big2-ps4_Shipping.elf": [
        ("Uncharted 2 aim sensitivity above 1 (aim speed range check)", [
            ("c5f82e05 ???????? 7649 488b05", 8, bytes.fromhex("7649"), bytes.fromhex("eb49")),
        ]),
        ("Uncharted 2 aim sensitivity slider up to 10", [
            ("81f9d6c2ba1a 0f85???????? 4989ff 4c8d35???????? c5fa1005 75fa8800", 26,
             bytes.fromhex("75fa8800"), bytes.fromhex("4de08800")),
        ]),
    ],
    # Uncharted 3: the check in UpdateAiming3Settings (0x927fe5). The slider's value -> notch
    # (0x62bf60) and notch -> value (0x62c090) functions keep min/mid/max in registers (0, 0.5,
    # 1.0); the aim setting's branch in each is rewritten in place: the same per-profile address
    # (array 0x17f97a0 + profile * 64 + 0x20, in fewer bytes: imul, then sign extension) and max =
    # 1.0 doubled twice = 4.0. The left half keeps its 0.1 notches, the right half goes 0.5 to 4.0.
    "big3-ps4_Shipping.elf": [
        ("Uncharted 3 aim sensitivity above 1 (aim speed range check)", [
            ("c5fa1015???????? c5f82ed0 7351 488b05", 12, bytes.fromhex("7351"), bytes.fromhex("eb51")),
        ]),
        ("Uncharted 3 aim sensitivity slider up to 10 (value -> notch)", [
            ("81f9d6c2ba1a7547 488d05dd63190148630048c1e006488d0dcfd71c01488d440120eb2b", 8,
             bytes.fromhex("488d05dd63190148630048c1e006488d0dcfd71c01488d440120eb2b"),
             bytes.fromhex("6b05dd63190140488d0df6d71c014801c8f30f590d13c1b4ffeb2c90")),
        ]),
        ("Uncharted 3 aim sensitivity slider up to 10 (notch -> value)", [
            ("3dd6c2ba1a7520 488d0da662190148630948c1e106488d1598d61c01488d4c0a20c5f828daeb36", 7,
             bytes.fromhex("488d0da662190148630948c1e106488d1598d61c01488d4c0a20c5f828daeb36"),
             bytes.fromhex("6b0da662190140488d15bfd61c014801d1c5f828daf30f590dd8bfb4ffeb3790")),
        ]),
    ],
}

# FrameBegin (ndlib fg-draw-mgr.cpp, all three games, 1.02) frees frame N-3's instances and
# asserts that frame's end-of-pipe GPU timestamp is set (m_gfxEopTick of the render frame params,
# 32 slots: +0xa28, Uncharted 1 +0xa08). Players' crash logs (GitHub #11/#12/#17, RTX 3050 and
# 5060, and ours) show it after 40-55 ms stalls (shader compiles, waits for a GPU that fell behind):
# the timestamp, written when the GPU gets there (or after a ray-cast readback lands), was not
# there yet. On the PS4 the GPU never lags that far. The assert's path (59 bytes up to where the
# check continues) becomes a wait for the timestamp: pause in a loop until it is set, at most
# 50 million times (about 0.1-1.5 s by CPU), then carry on. rdx (frame N-3) is kept; the rest of
# the path's registers were scratch there. UNCHARTED_FRAME_WAIT=0 keeps the assert.
def frame_begin_wait(offset):
    code = (bytes.fromhex("488dbc08") + offset.to_bytes(4, "little")  # lea rdi, [rax + rcx + offset]
            + bytes.fromhex("be80f0fa02")  # mov esi, 50000000
            + bytes.fromhex("48833f00")  # loop: cmp qword ptr [rdi], 0
            + bytes.fromhex("7506")  # jne done
            + bytes.fromhex("f390")  # pause
            + bytes.fromhex("ffce")  # dec esi
            + bytes.fromhex("75f4")  # jnz loop
            + bytes.fromhex("eb20"))  # done: jmp to where the check continues
    return code + b"\xcc" * (59 - len(code))


FRAME_BEGIN_ASSERTS = {  # executable: (the check and its assert path, timestamp offset)
    "eboot.bin": ("4883bc08080a000000753b488b057035be004885c0742d488d3dd2053400488d35710434004889d3"
                  "488d15fd053400488d0dd01c350041b8ea0000004531c9ffd04889dacd41", 0xa08),
    "big2-ps4_Shipping.elf": ("4883bc08280a000000753b488b05609b99004885c0742d488d3dad5f2e00488d354c5e2e00"
                              "4889d3488d15d85f2e00488d0d38ff210041b8ea0000004531c9ffd04889dacd41", 0xa28),
    "big3-ps4_Shipping.elf": ("4883bc08280a000000753b488b05f06edb004885c0742d488d3d7df56400488d351cf46400"
                              "4889d3488d15a8f56400488d0d6409570041b8ea0000004531c9ffd04889dacd41", 0xa28),
}
FRAME_BEGIN_WAIT_PATCHES = {
    executable: [(f"FrameBegin waits for frame N-3's GPU timestamp (no m_gfxEopTick assert)", [
        (code, 11, bytes.fromhex(code)[11:], frame_begin_wait(offset)),
    ])]
    for executable, (code, offset) in FRAME_BEGIN_ASSERTS.items()
}

# Uncharted 3 (1.02) Player::UpdateFocus (player.cpp:1897, 0xbcee10) springs the point Nate looks
# at ([player + 0xef0], velocity + 0xf00) towards the target the player gives (kept at rbp-0x80) and
# asserts the result is not NaN (GitHub #13: crash climbing the fort in chapter 8). Once NaN it
# stays NaN, and the function's own reset (0xbcf27a, taken when the point is over 6 m off) never
# runs for it: NaN compares false. The assert's path (53 bytes) now takes that reset instead when
# the target itself is a number (velocity register xmm5 zeroed first, as on the reset's usual
# way in); a NaN target still asserts. UNCHARTED_FOCUS_RESET=0 keeps the original.
# The 1.00 checks and assert paths (exact bytes; each occurs once in its 1.00 executable only).
U3_FOCUS_100 = ("c4e37904cb00c5f0c2c900c5f850c183f80f7438e8c3c110004885c07427488d3dd698c100"
                "488d350595c100488d15e598c100488d0d3b95c10041b8690700004531c9ffd0cd41")
U2_FOCUS_100 = ("c4e37904c900c5f0c2c900c5f850c183f80f7438e8a8d71a004885c07427488d3d4c9c8300"
                "488d354b998300488d155b9c8300488d0d7e99830041b84d0400004531c9ffd0cd41")
U2_SPEED_102 = ("e83843b300488945e048817de000000000742f488d3dc7fcde00488d359df9de00488d151dfdde00"
                "488d0dd2f9de0049b9000000000000000041b895070000ff55e0eb00cd41eb00")
U2_SPEED_100 = ("e8e83a0800488945e048817de000000000742f488d3d87a77400488d355da47400488d15dda77400"
                "488d0d92a4740049b9000000000000000041b895070000ff55e0eb00cd41eb00")
U2_SPEED_FIX = bytes.fromhex("c5f857c0c5fa118340050000eb3c") + b"\xcc" * 58
VEHICLE_SPEED_NAN_PATCHES = {
    "big2-ps4_Shipping.elf": [
        # 9 Nov 2026 (GitHub #381, #346: chapter 21 convoy, only above 60 FPS): a vehicle's speed
        # controller (0xa8e680) takes its frame time as ticks of 1/300 s (game clock 0x1116180 +
        # 0x90, times 0.00333) and divides the speed error's change by it; a frame shorter than a
        # tick (above 60 FPS, frames bunch up after a stall) counts 0 ticks, the division gives
        # inf or NaN, and SetTargetSpeed (0x5240) asserts IsFinite(m_targetSpeed_mps) and halts
        # (int 0x41). Its assert path becomes: that frame's target speed is 0, then the normal
        # exit; the next frame's ticks are whole again. At 60 FPS the path is never taken.
        # 1.00 (14 Nov 2026): the same code, only the call and lea displacements differ. Exact
        # patterns: each version's bytes match only its own executable (a wildcard pattern matched
        # 1.00 too, and the byte check then stopped the start).
        ("Uncharted 2 vehicle target speed: not finite -> 0 for that frame (above 60 FPS)", [
            ("c5fa108340050000 e8???????? a801 7548 " + U2_SPEED_102, 17, bytes.fromhex(U2_SPEED_102),
             U2_SPEED_FIX),
            ("c5fa108340050000 e8???????? a801 7548 " + U2_SPEED_100, 17, bytes.fromhex(U2_SPEED_100),
             U2_SPEED_FIX),
        ]),
    ],
}
FOCUS_NAN_PATCHES = {
    "big3-ps4_Shipping.elf": [
        ("Uncharted 3 player focus: reset instead of asserting on NaN", [
            ("c4e37904cb00c5f0c2c900c5f850c183f80f743a488b05f73302014885c07427488d3d74ff8900"
             "488d3546fd8900488d1583ff8900488d0d6ece7d0041b86a0700004531c9ffd0cd41", 20,
             bytes.fromhex("488b05f73302014885c07427488d3d74ff8900488d3546fd8900488d1583ff8900"
                           "488d0d6ece7d0041b86a0700004531c9ffd0cd41"),
             bytes.fromhex("c5d057edc5f8284580c5f8c2c800c5f850c183f80f0f84a5feffffcd41") + b"\xcc" * 24),
            # 1.00 (26 Oct 2026, GitHub #148: the same assert, int 0x41 at 0x3908e9, on a copy
            # without update 1.02): the same function at 0x390330. The assert path at 0x3908b8 is
            # 51 bytes (it fetches the handler with a call); the target sits at rbp-0xa0, the
            # reset is 0x390779 and its velocity register is xmm4.
            (U3_FOCUS_100, 20, bytes.fromhex(U3_FOCUS_100)[20:],
             bytes.fromhex("c5d857e4c5f8288560ffffffc5f8c2c800c5f850c183f80f0f84a3feffffcd41")
             + b"\xcc" * 19),
        ]),
    ],
    # Uncharted 2 (1.02) PlayerBase::UpdateFocus (player-base.cpp:1101, 0x7272e0): the same spring
    # (point [player + 0x2b0], velocity + 0x2c0, target at rbp-0x60) and the same NaN assert (GitHub
    # #24, and the user's own U2 session on 16 Oct). Its reset when the point is far off (0x72769a)
    # snaps the point to the target. The assert's path (53 bytes) now clears the velocity and takes
    # that snap when the target is a number; a NaN target still asserts.
    "big2-ps4_Shipping.elf": [
        ("Uncharted 2 player focus: reset instead of asserting on NaN", [
            ("c4e37904c900 c5f0c2c900 c5f850c1 83f80f 743a 488b05???????? 4885c0 7427 488d3d????????"
             " 488d35???????? 488d15???????? 488d0d???????? 41b84d040000 4531c9 ffd0 cd41", 20,
             bytes.fromhex("488b05e267e4004885c07427488d3d7d4c7600488d352c4b7600488d158c4c7600"
                           "488d0dbdcb6c0041b84d0400004531c9ffd0cd41"),
             bytes.fromhex("c5f8284da0c5f0c2d100c5f850c283f80f7511c5e857d2c5f82993c0020000"
                           "e9e7feffffcd41") + b"\xcc" * 15),
            # 1.00 (26 Oct 2026, GitHub #24's first U2 log: int 0x41 at 0x33ba44): the same function
            # at 0x33b4f0, assert path at 0x33ba13 (51 bytes). Its snap (0x33b8f9) takes the target
            # from rbp-0x60 as in 1.02 (and its y from rbp-0xa0, stored on every way in).
            (U2_FOCUS_100, 20, bytes.fromhex(U2_FOCUS_100)[20:],
             bytes.fromhex("c5f8284da0c5f0c2d100c5f850c283f80f7511c5e857d2c5f82993c0020000"
                           "e9c2feffffcd41") + b"\xcc" * 13),
        ]),
    ],
}


# 1 Nov 2026, GitHub #205, #304 (Uncharted 1), #326 (Uncharted 3, the alley cutscene after the first
# mission): "read access to 0000000000000020" in the same engine job in all three games (U1 1.02
# image 0x616aa0, U2 0xd24fb0, U3 0xf88f10). Its creator (U3 0xf6da4b) allocates a small record
# {object, object->+0x78} and queues the job with it; the job copies the descriptor that +0x78
# points at (mov rax, [r10+8]; mov rcx, [rax+0x20]). When the object's descriptor is not set yet
# (on the PS4 its data was in place earlier) that pointer is null and the job reads address 0x20.
# The two loads now jump to a stub that ends the job for this frame when the pointer is null
# (at the function's own exit path, which pops the profiler scope it pushed), and otherwise carries
# on as before. The stub sits in the dead assert path of that exit ("profiler stack empty"), which
# still starts with int 0x41. UNCHARTED_JOB_PARAMS_GUARD=0: not applied.
# 1 Nov 2026 (GitHub #293, Uncharted 1 and 2 "pAction != NULL" at high frame rates): the player's
# move actions come from a bitmap pool (U2 CreateAction 0x5df3b0: capacity [pool+0x118]) made with
# 64 slots where the character is set up (mov edx, 6; mov ecx, 64; mov r8d, 32). Two move states that
# swap every frame each keep an action per swap; at 120-144 FPS a burst (landing into a fight) fills
# the pool and the assertion stops the game. The pool gets 256 slots (a little more of the
# character's heap). One site in U1 (0x26ae75 in the 1.02 eboot) and one in U2; U3 has no such pool.
# UNCHARTED_MOVE_POOL=0: not applied.
MOVE_ACTION_POOL_PATCH = ("player move action pool: 256 slots (#293)", [
    ("ba06000000 b940000000 41b820000000", 5, bytes.fromhex("b940000000"), bytes.fromhex("b900010000")),
])
# 4 Nov 2026, Uncharted 2 chapter 21 (the convoy): Elena's truck sinks 2-4 m into the snow for about
# half a second after a bump. The bump plays an animation on the truck by adding a node to its
# animation blend (1.02 0x399700: node, anim, params); adding a node copies the params' bool at +0x11
# into bit 2 of the previous node's flags as (flag << 2). The play-animation call the convoy uses
# never writes that bool, so it holds whatever was on the stack: 0x64 << 2 also sets bit 4 ("the
# reference frame follows the object"), the rail animation then takes the truck's own last position
# as its base every frame and the bump's offsets pile up. On the PS4 the stack held other values.
# Only bit 0 of the bool is used now: and cl, 1; shl cl, 2; and byte [rax+0x80], 0xfb;
# or [rax+0x80], cl; nop (the same 20 bytes; dl and the flags are not read after them).
# UNCHARTED_CONVOY_SINK=0: not applied.
CONVOY_SINK_PATCH = ("Uncharted 2 convoy: animation node flag from bit 0 of its bool", [
    ("11 8a9080000000 c0e102 80e2fb 08ca 889080000000", 1,
     bytes.fromhex("8a9080000000c0e10280e2fb08ca889080000000"),
     bytes.fromhex("80e101c0e10280a080000000fb08888000000090")),
])

# 17 Nov 2026 (GitHub #414: "Water rippling effects too fast at high fps", all three games):
# ndlib/water/rain-mgr.cpp's per-frame water-bump/rain setup computes the frame time and stores it
# in the state passed to RipplesWork / WaterBump Work (the compute-shader time step at state+0x58,
# consumed by the ripple pass 0xcea530 in U2). The frame time is computed from the clock and then,
# whenever it is positive, replaced by the fixed constant 1/60 (0x3c888889). At 60 FPS a frame is
# exactly 1/60 s, so that was invisible; at 120 FPS the simulation still advances 1/60 s per frame
# (twice real time), and the ripple propagation/animation accelerates with the frame rate. The
# override now stores min(frame time, 1/60): <=60 FPS (and paused frames, dt <= 0) keep the old
# behaviour exactly, while above 60 FPS the step follows real time. The separate active value
# 30.0 at state+0x5C (dt > 0 ? 30.0 : 0.0) is unchanged. 1.02 (CUSA02344) executables analysed:
# eboot.bin sha256 dc017b45da8978bb11a0a11d940e96d98fa07f3c066a3debba043714432212f8;
# big2-ps4_Shipping.elf 5047b693b1c6fd06ccb1eacecacee60b6183bedc18d023cac276e1ec6009dfe2;
# big3-ps4_Shipping.elf 02c111aa7e73e445d71a1ad861702811f31d471abc61caf01732d55a77eb1c38.
# U1 eboot.bin: setup 0x5d4968 (clock 0xa66f10 + 0x70 ticks * 1/300 at 0x804c90); branch 0x5d4998
# takes the 1/60 override at 0x5d49a6. There dt is only in [rbp-0x3c], so that load jumps to a
# 23-byte stub in the code segment's zero padding at 0x920180: load dt, vminss with the same
# 1/60 constant, store it back, jump to 0x5d49b3. U2 big2-ps4_Shipping.elf: setup 0xce8b21 (clock
# 0x1116180 + 0x90 ticks * 1/300 at 0xce8b30), override 0xce8b5f (1/60 at 0xe68e50) becomes
# vminss xmm4, xmm4, [1/60]. U3 big3-ps4_Shipping.elf: setup 0xf3e898 (frame seconds already a
# float at [unk_17b4a90 + 0x9c]), override 0xf3e8c7 (1/60 at 0x144b854) becomes the same vminss.
# Exact 1.02 patterns, each occurs once in its executable; another version matches no variant and
# is left untouched ("NOT applied"). UNCHARTED_WATER_RIPPLE_DT=0 keeps the original behaviour.
WATER_RIPPLE_DT_PATCHES = {
    "eboot.bin": [
        ("Uncharted 1 water ripples: simulation time step follows the frame rate (above 60 FPS)", [
            ("c5fa2a4070 c5fa590d1b032300 c5fa114dc4 c5f857c0 c5f82ec8 c5fac2c101 c5fa100d05032300"
             " c5f854c1 c5fa1145a8 7707 c5fa1155c0 eb12 c5fa1155c0 c5fa1005ea022300 c5fa1145c4", [
                (0x3e, bytes.fromhex("c5fa1005ea022300"), bytes.fromhex("e9d5b73400909090")),
                (0x920180 - 0x5d4968, bytes(23),
                 bytes.fromhex("c5fa1045c4 c5fa5d050b4beeff c5fa1145c4 e91c48cbff")),
            ]),
        ]),
    ],
    "big2-ps4_Shipping.elf": [
        ("Uncharted 2 water ripples: simulation time step follows the frame rate (above 60 FPS)", [
            ("488d0558d64200 c5fa2a8090000000 c5fa592510031800 c5f857c0 c5f82ee0 c5fac2c401"
             " c5fa100dff021800 c5f854c1 7707 c5fa1145bc eb0d c5fa1145bc c5fa1025e9021800",
             0x3e, bytes.fromhex("c5fa1025e9021800"), bytes.fromhex("c5da5d25e9021800")),
        ]),
    ],
    "big3-ps4_Shipping.elf": [
        ("Uncharted 3 water ripples: simulation time step follows the frame rate (above 60 FPS)", [
            ("c5fa10a09c000000 c5f857c0 c5f82ec4 c5fac2c401 c5fa100d9bcf5000 c5f854c1 7207"
             " c5fa1145bc eb0d c5fa1145bc c5fa102585cf5000",
             0x2f, bytes.fromhex("c5fa102585cf5000"), bytes.fromhex("c5da5d2585cf5000")),
        ]),
    ],
}


def water_ripple_dt_patches(executable):
    """WATER_RIPPLE_DT_PATCHES for this executable (UNCHARTED_WATER_RIPPLE_DT=0: off)."""
    if os.environ.get("UNCHARTED_WATER_RIPPLE_DT", "1") == "0":
        return []
    return WATER_RIPPLE_DT_PATCHES.get(executable, [])


# gow3 5 Nov 2026: Uncharted 2's leg IK (character-leg-ik.cpp:391, IsFinite(deltaTransform)) asserts
# on a NaN root delta (upstream #88/#253, the chapter 1 train wreck). The assert path is taken only
# when the vector compare found a non-finite lane (vmovmskps; test; jz over it); it now zeroes the
# delta ([r15]) for that frame and goes on where the finite path goes on. 1.02: 58 bytes (the
# handler from a global, then the reload of [r15]); 1.00: 51 bytes (the handler from a call; the
# reload follows). Each occurs once in its executable. UNCHARTED_LEG_IK_RESET=0: not applied.
LEG_IK_NAN_PATCHES = {
    "big2-ps4_Shipping.elf": [
        ("Uncharted 2 leg IK: a NaN delta is zeroed instead of asserting", [
            ("488b05b8cb0f01 4885c0 7427 488d3df8a2a000 488d35c3a1a000 488d15d486a500 488d0d932f9800"
             " 41b887010000 4531c9 ffd0 cd41 c4c1782807", 0,
             bytes.fromhex("488b05b8cb0f014885c07427488d3df8a2a000488d35c3a1a000488d15d486a500"
                           "488d0d932f980041b8870100004531c9ffd0cd41c4c1782807"),
             bytes.fromhex("c5f857c0c4c1782907eb2f") + b"\xcc" * 47),
            ("e8a3cbbfff 4885c0 7427 488d3d1bfe2500 488d3592fc2500 488d1506fe2500 488d0dd1fc2500"
             " 41b887010000 4531c9 ffd0 cd41", 0,
             bytes.fromhex("e8a3cbbfff4885c07427488d3d1bfe2500488d3592fc2500488d1506fe2500"
                           "488d0dd1fc250041b8870100004531c9ffd0cd41"),
             bytes.fromhex("c5f857c0c4c1782907eb2d") + b"\xcc" * 40),
        ]),
    ],
}

JOB_PARAMS_GUARD = {  # executable: (pattern start, the two loads, exit landing, cave)
    "eboot.bin": ("49c7424800000000488b05a4b6b80049894210498b4208488b482049894a18488b4818",
                  0x616aed, 0x616b00, 0x6175ab, 0x617602),
    "big2-ps4_Shipping.elf": ("49c7424800000000488b0514e4940049894210498b4208488b482049894a18488b4818",
                              0xd24ffd, 0xd25010, 0xd25ab9, 0xd25b10),
    "big3-ps4_Shipping.elf": ("49c7424800000000488b05c4c3d60049894210498b4208488b482049894a18488b4818",
                              0xf88f5d, 0xf88f70, 0xf89a19, 0xf89a70),
}
JOB_PARAMS_CAVE_ORIGINAL = {  # the first 24 bytes of each dead assert path (mov rax, [rip+..]; ...)
    "eboot.bin": "488b05efe6a9004885c07427488d3d2ce91e00488d35c4e7",
    "big2-ps4_Shipping.elf": "488b05618484004885c07427488d3dfa731800488d35ef71",
    "big3-ps4_Shipping.elf": "488b05418dc6004885c07427488d3d08414f00488d35fd3e",
}


def job_params_guard_patch(executable):
    pattern, start, loads, landing, cave = JOB_PARAMS_GUARD[executable]
    stub_at = cave + 2                                              # after the kept int 0x41
    stub = bytes.fromhex("cd41 498b4208 4885c0")                    # int 0x41; mov rax,[r10+8]; test
    stub += b"\x0f\x84" + struct.pack("<i", landing - (cave + len(stub) + 6))   # jz exit landing
    stub += bytes.fromhex("488b4820")                               # mov rcx, [rax+0x20]
    stub += b"\xe9" + struct.pack("<i", (loads + 8) - (cave + len(stub) + 5))  # jmp back
    original = bytes.fromhex(JOB_PARAMS_CAVE_ORIGINAL[executable])
    assert len(stub) == len(original) == 24
    jump = b"\xe9" + struct.pack("<i", stub_at - (loads + 5)) + b"\x90\x90\x90"
    return ("Engine job: skip a job whose descriptor is not set yet instead of reading null (#205 #304 #326)", [
        (pattern, [(loads - start, bytes.fromhex("498b4208488b4820"), jump),
                   (cave - start, original, stub)]),
    ])


def u3_light_ortho_guard_patch():
    """28 Oct 2026, GitHub #284 (Uncharted 3 1.02, "Stay in the Light", RTX 4070, after 38 min):
    the game asserts "zscale*n+zoffset" in CreateOrthographicProjection (render-camera.h:441,
    int 0x41 at image 0xf77095). The ortho builder 0xf768d0 fits a light camera around the main
    camera's view slice (near 0.01 m, far from the light's settings or 50 m) and asserts its own
    near plane maps to depth 0, which fails only when the box's depth is 0, infinite or NaN. Its
    caller 0xf3c7e0 (scene-view light camera, called from 0xee64b4 when a light entry is active)
    normalises the light direction and has 0x11c3390 build a light basis by Gram-Schmidt against
    (1,0,0), both with rsqrt and no guard: a zero direction, or one exactly along +-X, gives
    0 * inf = NaN in both light matrices (and a NaN/inf far does the same to the corners). The
    call site (0xf3cad8) now calls a stub that checks the two light matrices (rbp-0x1b0, 8 rows)
    and the far value for NaN/inf: good -> on to 0xf768d0 as before; bad -> this frame's update
    of that light camera is skipped (the ortho build and its follow-up 0x11c0d30 both), so it
    keeps the last good frame's matrices instead of NaN ones. The stub sits in the dead path of
    the neighbouring far-plane assert (0xf770b7, 171 bytes), which still starts with int 0x41;
    the near-plane assert itself is unchanged. UNCHARTED_LIGHT_ORTHO_GUARD=0: not applied."""
    pattern = "c5fa100524ed5000 c5fa108d0cfeffff e8f39d0300 4c89e7 e84b422800"  # 0xf3cac8
    path = 0xf770b7 - 0xf3cac8                # the far-plane assert's path, from the pattern start
    builder = 0xf768d0 - 0xf3cac8
    original = bytes.fromhex(
        "488b05fab6c7004885c00f8499000000488d3dcf4c5300488d352a2252004989d6488d15a14c53004989dc"
        "4889cb488d0d6451430041b8ba0100004531c9c57829adf0feffffc57829b5e0feffffc57829bdd0feffff"
        "c5f82995c0feffffc5f829a5b0feffffc5f829ada0feffffffd0c5f828ada0feffffc5f828a5b0feffff"
        "c5f82895c0feffffc57828bdd0feffffc57828b5e0feffffc57828adf0feffff4889d94c89e34c89f2cd41")
    stub = bytes.fromhex("cd41")                                       # int 0x41 (the old path's start)
    stub += bytes.fromhex("c5f8289d50feffff c5e05cdb")                 # xmm3 = row0 - row0 (NaN if not finite)
    for row in range(1, 8):                                            # + (row - row) for rows 1..7
        stub += bytes.fromhex("c5f828a5") + struct.pack("<i", -0x1b0 + 0x10 * row)  # vmovaps xmm4, [rbp-..]
        stub += bytes.fromhex("c5d85ce4 c5e058dc")                     # vsubps xmm4,xmm4,xmm4; vaddps xmm3,xmm3,xmm4
    stub += bytes.fromhex("c5f25ce1 c5e258dc")                         # + (far - far) (xmm1)
    stub += bytes.fromhex("c5e0c2db03 c5f850c3 85c0 7505")             # any lane NaN? -> bad
    stub += b"\xe9" + struct.pack("<i", builder - (path + len(stub) + 5))  # good: jmp 0xf768d0
    stub += bytes.fromhex("4883042408 c3")                             # bad: return past the follow-up call
    assert len(stub) <= len(original)
    call = b"\xe8" + struct.pack("<i", (path + 2) - (0x10 + 5))
    return ("Uncharted 3 light camera: skip a NaN light ortho instead of asserting (#284)", [
        (pattern, [(0x10, bytes.fromhex("e8f39d0300"), call),
                   (path, original, stub.ljust(len(original), b"\xcc"))]),
    ])


U1_SHADOW_ORTHO_BASE = 0x5a7937
U1_SHADOW_ORTHO_CAVE = 0x911600
U1_SHADOW_ORTHO_STUB_SIZE = 0x100


def u1_shadow_ortho_guard_patch():
    """GitHub #456 (Drake's Fortune 1.02, port 0.9.2, RTX 3080): "zscale*n+zoffset" assertion in
    CreateOrthographicProjection (rendercamera.h:601, int 0x41 at image 0x609c7c), called from
    0x5a7943 in the per-frame sun-shadow cascade setup. Each active cascade supplies a near/far
    pair (xmm0/xmm1), renders the eight corners of its camera slice through 0x4d59b0, then fits
    an orthographic projection around the corners transformed by a 4x4 matrix. 0x6094a0 pads
    the light-space minimum z by 30 m, so for finite data its half-depth (xmm11) is at least
    15 m and the near/far depth checks cannot fail. A non-finite camera slice, matrix or bound
    makes that half-depth inf/NaN, which is the observed assertion and fatal int 0x41.

    The call at 0x5a793e now calls a stub that checks the two 4x4 matrices (the copies at
    rbp-0x400 and rbp-0x3c0) and the camera projection fields that 0x4d59b0 reads. (0x4d59b0
    already replaces a non-finite near/far with the camera's own fields, so those arguments are
    left alone.) A non-finite matrix pair is replaced with identity matrices in the caller's
    scratch copies and the builder still runs, so this cascade's camera is initialized even on
    its first frame; merely skipping the call leaves it at zero and the shadow pass asserts
    zoom > 0. If the camera's own projection is non-finite the call is skipped, keeping that
    cascade's last good state for the frame. The stub lives in unused zero padding at the end
    of the executable segment. UNCHARTED_U1_SHADOW_ORTHO_GUARD=0: off."""
    # First 5 bytes are call 0x4d59b0; the call at +7 (0x5a793e) is replaced by call our stub.
    pattern = "488bb5a8fbffff e85d1b0600 488d3d76ec8c00"
    stub = bytes.fromhex(
        "4c8d9500fcffff41bb20000000418b02"          # r10=rbp-0x400, 32 dwords
        "250000807f3d0000807f740b4983c204"          # mask/cmp; next dword
        "41ffcb75e8eb494c8d9500fcffff4c8d"          # loop; all finite -> camera check
        "1d8b000000b802000000c4c1781023c4"          # bad: r10=rbp-0x400, identity ptr, 2
        "c1781122c4c178106b10c4c178116a10"          # identity rows 0,1
        "c4c178107320c4c178117220c4c17810"          # identity rows 2,3
        "7b30c4c178117a304983c240ffc875ca"          # next matrix
        "8b86b8000000250000807f3d0000807f"          # camera +0xb8 finite?
        "743c8b86c8000000250000807f3d0000"          # camera +0xc8 finite?
        "807f742a4c8d96d000000041bb100000"          # r10=camera+0xd0, 16 dwords
        "00418b02250000807f3d0000807f740e"          # projection dword finite?
        "4983c20441ffcb75e8e9e27dcfffc390"          # next dword; good jmp 0x6094a0; skip ret
        "0000803f000000000000000000000000"          # identity rows
        "000000000000803f0000000000000000"
        "00000000000000000000803f00000000"
        "0000000000000000000000000000803f")
    assert len(stub) == U1_SHADOW_ORTHO_STUB_SIZE
    assert struct.unpack_from("<i", stub, 0xba)[0] == 0x6094a0 - (U1_SHADOW_ORTHO_CAVE + 0xbe)
    call = b"\xe8" + struct.pack("<i", U1_SHADOW_ORTHO_CAVE - (0x5a793e + 5))
    return ("Uncharted 1 shadow cascades: skip a non-finite ortho camera update instead of asserting (#456)", [
        (pattern, [(7, bytes.fromhex("e85d1b0600"), call),
                   (U1_SHADOW_ORTHO_CAVE - U1_SHADOW_ORTHO_BASE, bytes(U1_SHADOW_ORTHO_STUB_SIZE), stub)]),
    ])


def u1_shadow_ortho_test_patch(guarded=True):
    """Test knob for the #456 guard (UNCHARTED_TEST_U1_SHADOW_ORTHO_NAN=1, never in the launcher):
    point the 0x5a793e call at a stub that fills the caller's whole 4x4 matrix copy at
    rbp-0x400 with quiet NaNs, then continues to the guard (or, with the guard disabled,
    straight to the original 0x6094a0). The unguarded code transforms the cascade corners to
    NaN and hits the CreateOrthographicProjection assertion; the guarded code substitutes
    identity matrices and still builds a finite projection."""
    original_call = bytes.fromhex("e85d1b0600")
    if guarded:
        call_to_guard = b"\xe8" + struct.pack("<i", U1_SHADOW_ORTHO_CAVE - (0x5a793e + 5))
        pattern = "488bb5a8fbffff " + call_to_guard.hex() + " 488d3d76ec8c00"
        current_call = call_to_guard
        target = U1_SHADOW_ORTHO_CAVE
    else:
        pattern = "488bb5a8fbffff e85d1b0600 488d3d76ec8c00"
        current_call = original_call
        target = 0x6094a0
    injector = 0x911800
    stub = bytes.fromhex("4c8d9500fcffff b80000c07f 41bb10000000"
                         "418902 4983c204 41ffcb 75f4"
                         "e9") + struct.pack("<i", target - (injector + 35))
    assert len(stub) == 35 and len(current_call) == 5
    new_call = b"\xe8" + struct.pack("<i", injector - (0x5a793e + 5))
    return ("Uncharted 1 TEST: NaN shadow-camera matrix (UNCHARTED_TEST_U1_SHADOW_ORTHO_NAN)", [
        (pattern, [(7, current_call, new_call),
                   (injector - U1_SHADOW_ORTHO_BASE, bytes(len(stub)), stub)]),
    ])


# Test knob for the #284 guard (UNCHARTED_TEST_LIGHT_ORTHO_NAN=1, never in the launcher): the light
# direction's normalisation (0xf3c964 vmulps xmm0, xmm0, xmm1) becomes vxorps xmm0, xmm0, xmm0, so
# every active light camera gets a zero direction -> NaN light matrices -> the #284 assert. The
# Chateau save has no such light active, so the knob also opens the caller's gate (0xee6481 je and
# 0xee649a jae, both skipping the light camera, become nops): the camera is built every frame.
U3_TEST_LIGHT_ORTHO_NAN = ("Uncharted 3 TEST: zero light-camera direction (UNCHARTED_TEST_LIGHT_ORTHO_NAN)", [
    ("c5e8591db41d4f00 c5e059c9 c5e85cc9 c5f859c1 c5f8298510feffff", 16,
     bytes.fromhex("c5f859c1"), bytes.fromhex("c5f857c0")),
])
U3_TEST_LIGHT_ORTHO_GATE = ("Uncharted 3 TEST: light camera built every frame (UNCHARTED_TEST_LIGHT_ORTHO_NAN)", [
    ("488b8360010000 c5f82e8010050000 7436 c5fa1005e94f5600 488b8360010000 c5f82e80680a0000 731d",
     [(15, bytes.fromhex("7436"), bytes.fromhex("9090")), (40, bytes.fromhex("731d"), bytes.fromhex("9090"))]),
])

# The most common Drake's Fortune crash (GitHub #27, #30, #42, #62: "execute access to 0", called
# from 0x64011f; Uncharted 2 and 3 have the same code). For each shader the constant-update code
# fills a table (a 0x28-byte header, then 0x30-byte entries whose 16-bit word picks the member
# function a draw calls later) in a leaf function (U1 1.02 0x63df10, U2 0xd645f0, U3 0x12d6cf0)
# that keeps its running entry indices in the 128 bytes below rsp. The tables lie in a ring next
# to GPU data, so one can cross into a page the GPU tracker has write-protected, and the store
# there faults in the middle of the function. Windows builds the exception frame on the same stack
# and its x64 ABI promises nothing below rsp (the 26300 build on our test PC happens to leave
# 1.6 KB free, which is why it never crashed here; a reporter runs Windows 10). An index then
# reads 0, an entry is written over another, and the walk calls the null member its stale word
# selects. The function's start now jumps to a stub that writes each page of the table once
# (lock or byte [p], 0: no value changes) before anything lives below rsp, then carries on: a
# protected page faults there, harmlessly. The stub sits in a dead assert path nearby, which
# still starts with int 0x41, so that assert still stops the game. UNCHARTED_CUE_PRETOUCH=0: off.
CUE_TABLE_FILL = "55 41 57 41 56 41 55 41 54 53 49 b9 00 24 00 0d 10 00 00 00 48 c7 07 00 00 00 00 45 31 f6"


def cue_pretouch_variant(cave, original):
    """The table fill's first 5 bytes (push rbp; push r15; push r14) become a jump to the stub at
    `cave` (from the start of the function), which replaces the 53-byte assert path `original`."""
    stub = bytes.fromhex(
        "cd41"            # int 0x41 (the assert path's end, now its start)
        "89d0"            # mov eax, edx                 entries
        "486bc030"        # imul rax, rax, 0x30
        "488d440727"      # lea rax, [rdi + rax + 0x27]  the table's last byte
        "4889f9"          # mov rcx, rdi
        "f0800900"        # touch: lock or byte [rcx], 0
        "6681c9ff0f"      # or cx, 0xfff
        "48ffc1"          # inc rcx                      the next page
        "4839c1"          # cmp rcx, rax
        "76ef"            # jbe touch
        "55 4157 4156".replace(" ", ""))  # the moved instructions
    stub += b"\xe9" + struct.pack("<i", 5 - (cave + len(stub) + 5))  # jmp to the function's 6th byte
    original = bytes.fromhex(original)
    assert len(stub) <= len(original) == 53
    return (CUE_TABLE_FILL, [
        (cave, original, stub + b"\xcc" * (len(original) - len(stub))),
        (0, bytes.fromhex("5541574156"), b"\xe9" + struct.pack("<i", cave + 2 - 5)),
    ])


CUE_PRETOUCH_PATCHES = {  # 1.02: the assert path (r14d < 0x10000 in U1, line 0xae4 in U2/U3)
    "eboot.bin": [("constant tables: pages written before the fill (no fault inside it)", [
        cue_pretouch_variant(0xfd7a, "488b056780a6004885c07427488d3de3671d00488d35f8671d00488d1524681d00"
                                     "488d0dca671d0041b8ad0100004531c9ffd0cd41"),
    ])],
    "big2-ps4_Shipping.elf": [("constant tables: pages written before the fill (no fault inside it)", [
        cue_pretouch_variant(-0xa850, "488b05d14181004885c07427488d3dac8e1500488d35e9801500488d15b28e1500"
                                      "488d0daca5090041b8e40a00004531c9ffd0cd41"),
    ])],
    "big3-ps4_Shipping.elf": [("constant tables: pages written before the fill (no fault inside it)", [
        cue_pretouch_variant(-0xb690, "488b05517192004885c07427488d3d4c841b00488d35b4761b00488d1552841b00"
                                      "488d0dc80b0e0041b8e40a00004531c9ffd0cd41"),
    ])],
}

# Uncharted 2 "read access to 0 at guest offset 0xd09665" (GitHub #61 #113 #115 #164 #181 #187;
# 24 Oct 2026): the particle setup's run grouping (particle-setup.cpp; the same leaf in all three
# games: 1.02 U1 0x5fa2f0, U2 0xd09580, U3 0xf6bef0; 1.00 U1 0x4d0b80, U2 0x661150, U3 0x60dd70)
# keeps its loop bounds below rsp: [rsp-8] = array + 0x10, [rsp-0x10] = count - 1 (1.00:
# 1 - count). A page fault inside it (GPU write tracking) lets Windows build the exception frame
# right below the 16-aligned rsp: [rsp-0x10] comes back wrong, the end-of-array test fails and the
# look-ahead reads the entry one past the end (stale memory) and dereferences it. The reloads now
# take the same values from r10 (array) and r11 (count), which the function never changes. Same
# length, in place (analysis/triage-1022/d09665.md). UNCHARTED_RUN_GROUP_FIX=0: off.
RUN_GROUP_PATCH = ("particle run grouping: loop bounds from registers, not below rsp", [
    # 1.02: mov rcx,[rsp-8] -> lea rcx,[r10+0x10]; nop | mov r15,[rsp-0x10] -> lea r15,[r11-1]; nop
    ("4c8b27 488b4c24f8 4a8d1c31 4c8b7c24f0 4929f7", [
        (3, bytes.fromhex("488b4c24f8"), bytes.fromhex("498d4a1090")),
        (12, bytes.fromhex("4c8b7c24f0"), bytes.fromhex("4d8d7bff90")),
    ]),
    # 1.00: mov rcx,[rsp-8] -> the same lea | mov rcx,[rsp-0x10]; lea r8,[rcx+rsi]
    #       -> mov r8,rsi; sub r8,r11; inc r8   (rcx is zeroed right after, r8 = i + 1 - count)
    ("4c8b27 488b4c24f8 4a8d1c31 488b4c24f0 4c8d0431 4531ed", [
        (3, bytes.fromhex("488b4c24f8"), bytes.fromhex("498d4a1090")),
        (12, bytes.fromhex("488b4c24f04c8d0431"), bytes.fromhex("4989f04d29d849ffc0")),
    ]),
])

# Everything unlocked (launcher -> Advanced -> Unlock all chapters, UNCHARTED_UNLOCK=1): the three
# games keep Bluepoint's tweak flags "Unlock Chapter Select by default" and "Unlock Brutal
# difficulty by default" (debug menu; +2/+1 after the Crushing flag, which the Collection already
# sets). At start the game fills the first and the chapter one from the *bp-ucctweaks* table
# (Crushing on, chapters off); Brutal starts off. The chapter flag is now set where the table is
# read, Brutal where it is cleared (1.02; U1 has two copies of that constructor).
# Cheats (launcher -> Advanced -> Cheats, UNCHARTED_CHEATS=invincible,ammo,noreload,grenades,onehit):
# the games keep Naughty Dog's debug-menu switches ("Invincible Player", "Infinite Ammo", "No
# Reload", "Infinite Grenades", "One Hit Kills"; the menu itself is unreachable), each a byte the
# menu item points at. The runtime keeps the chosen ones set (GOW3_POKE). Update 1.02 addresses
# (guest image offsets); Uncharted 3's invincibility sits in an options block the game allocates,
# reached through the pointer at 0x16e2f80.
CHEATS = {
    "eboot.bin": {"invincible": "aa5ff8", "ammo": "ab9c01"},
    "big2-ps4_Shipping.elf": {"invincible": "104f877", "ammo": "104f84a", "noreload": "104f84b"},
    "big3-ps4_Shipping.elf": {"invincible": "*16e2f80+a7", "ammo": "17faa91", "grenades": "17faa92",
                              "noreload": "17faa93", "onehit": "17fab94"},
}

# 19 Oct: Uncharted 1 and 2 keep "Infinite Ammo" in their settings system (the Ultra Easy option
# sets it there, id 0xa6effd08 in U2), which writes the byte back every frame: a poke does not
# stick. Each place that reads it (`cmp byte [flag], 0; jne <infinite ammo>`) takes the jump as if
# it were set (1.02 code; the lea's displacement makes each pattern unique).
def _ammo_reader(pattern, jne_at):
    return (pattern, jne_at, b"\x75", b"\xeb")


# Unlock all rewards (launcher -> Advanced, UNCHARTED_UNLOCK_REWARDS=1): Naughty Dog's debug menu
# switches "Give all Store Items" and "Give All Movies" (the menu itself is unreachable), kept set
# like the cheats (GOW3_POKE): the games' unlock checks treat every reward (skins, weapons, render
# modes, art galleries, tweaks) and every story cutscene as unlocked while they are set. Nothing
# is written to the save: without them the Bonuses menus show the player's own progress again
# (21 Oct, Uncharted 3: Rewards 81/81, 47/47, 3/3, 6/6, 7/7 with them; 1/81 ... from the same save
# without). Update 1.02 image offsets.
REWARD_POKES = {
    "big2-ps4_Shipping.elf": ["1114178", "1114179"],
    "big3-ps4_Shipping.elf": ["17b2a94", "17b2a95"],
}
# Extra quality (launcher -> Advanced, 29 Oct 2026, the user's own build): debug-menu render
# switches of the engine kept set like the cheats (GOW3_POKE). Measured in Uncharted 2 (train yard,
# 1440p): hi-res local (lamp / flashlight) shadow buffer, PS4 default off, ~0% FPS; full resolution
# textures (no streamed lower mips), PS4 default off, ~1% FPS. Update 1.02 image offsets from
# analysis/big2-ps4_Shipping/eboot.elf (menu items at 0xba2ad0 and 0xbaa4f4); U1 not mapped yet.
QUALITY_POKES = {
    "big2-ps4_Shipping.elf": {"hires_shadows": ["1247d04"], "full_res_textures": ["1248300"]},
    # Uncharted 3: the same render-settings block at 0x18c6280 (menu items at 0xe0ac90, 0xe127f1).
    "big3-ps4_Shipping.elf": {"hires_shadows": ["18c6444"], "full_res_textures": ["18c6a40"]},
}
# 1 Nov 2026 (GitHub #169 "disable the depth of field"): the same debug menus' "Enable Depth of
# Field" (render-settings block + 0x1bd; U2 menu item 0xbca021, U3 0xe30f71), kept at 0 while
# chosen (launcher -> Advanced; UNCHARTED_NO_DOF=1). Uncharted 1 not mapped.
QUALITY_POKES["big2-ps4_Shipping.elf"].update({"no_dof": ["1247cfd=0"]})
QUALITY_POKES["big3-ps4_Shipping.elf"].update({"no_dof": ["18c643d=0"]})
# Drake's Fortune keeps each reward's status in its own record (bit 0 unlocked) and its debug
# switch also writes them, so its checks are patched instead: every reward reads as unlocked,
# usable and counted ("Unlocked 47 of 47"), and the Story Cutscenes list skips no chapter. The
# status bytes are not touched (nothing saved; earned rewards are still recorded). 1.02 code.
REWARD_PATCHES = {
    # Uncharted 2 and 3 let some rewards (tweaks, render modes) be enabled only once the game was
    # finished on the current difficulty or a harder one: the reward screen's item info sets
    # "needs the game finished" (+0xe) to 1 and clears it from the save's finished-difficulty bits.
    # It is now set to 0 (the user, 21 Oct: "cannot enable until you beat the game").
    "big2-ps4_Shipping.elf": [
        ("Uncharted 2 rewards can be enabled before the game is finished", [
            ("7441c6430e01833d401fa800", 5, bytes.fromhex("01"), bytes.fromhex("00"))]),
    ],
    "big3-ps4_Shipping.elf": [
        ("Uncharted 3 rewards can be enabled before the game is finished", [
            ("74054c39f0725c41c6450e01488d05", 11, bytes.fromhex("01"), bytes.fromhex("00"))]),
    ],
    "eboot.bin": [
        # IsUnlocked(item): `and al, 1` on status bit 0 -> `mov al, 1`
        ("Uncharted 1 rewards unlocked (item check)", [
            ("b001803f00750d4885f674098a86880000002401", 18, bytes.fromhex("24"), bytes.fromhex("b0"))]),
        # IsUnlocked(category, id)
        ("Uncharted 1 rewards unlocked (id check)", [
            ("75134d85e4740c418a8424880000002401eb02", 15, bytes.fromhex("24"), bytes.fromhex("b0"))]),
        # the "Unlocked N of 47" counter: `je skip` -> `je +0`
        ("Uncharted 1 rewards unlocked (counter)", [
            ("4c89f275154885c07422f68088000000017419", 18, bytes.fromhex("19"), bytes.fromhex("00"))]),
        # usable-by-id check: `je not` -> `je +0`
        ("Uncharted 1 rewards unlocked (usable by id)", [
            ("41803e00750af684088800000001741e488d55d4", 15, bytes.fromhex("1e"), bytes.fromhex("00"))]),
        # CanEnable: `test [item+0x88],1; sete dl` (dl = locked) -> `setb dl` (0: test clears CF)
        ("Uncharted 1 rewards unlocked (enable check)", [
            ("41f68688000000010f94c24584ff0f95c184c0", 9, bytes.fromhex("94"), bytes.fromhex("92"))]),
        # CanEnable's "finish the game on this difficulty first" reason (bit 1, the menu's
        # STORE_REQUIREMENT_CURRENT_DIFFICULTY_ENABLING): `mov r13b, 1` before the finished-
        # difficulty loop -> `mov r13b, 0` (the user, 21 Oct: a problem with rewards in U1)
        ("Uncharted 1 rewards can be enabled before the game is finished", [
            ("448bb87848000041b5014183ff067338", 9, bytes.fromhex("01"), bytes.fromhex("00"))]),
        # Story Cutscenes list: `cmp [node+0x50], 0; js skip` (chapter not reached) -> `js +0`
        ("Uncharted 1 story cutscenes unlocked", [
            ("488b7840837f50000f88880000004c8b4210", 10, bytes.fromhex("88"), bytes.fromhex("00"))]),
    ],
}

# GitHub #399: Naughty Dog's shipped debug mode, opt-in. illusion's Enable Dev Menu patches for
# Uncharted 1/2/3 (1.00 and 1.02) all rewrite the same instruction:
#   mov byte [r14+0x39ba], 1 -> mov byte [r14+0x39ba], 0
#   (41 c6 86 ba 39 00 00 01 -> 41 c6 86 ba 39 00 00 00)
# The original encoding is identical in both game versions, so matching it covers 1.00 and 1.02.
# The boot code then skips the retail debug-disable block and the dev-menu overlay stays enabled.
# Submenus may be incomplete without a devkit's debug memory; this is experimental and off by
# default. UNCHARTED_DEBUG_MENU=1: enable. Access: L3 + Touchpad Left (Quick Menu), L3 + Touchpad
# Right (Dev Menu), per the patch tool's usage notes.
DEBUG_MENU_PATCHES = {
    "eboot.bin": [
        ("Naughty Dog debug menu enabled (Uncharted 1 1.00/1.02)", [
            ("41 c6 86 ba 39 00 00 01", 7, bytes.fromhex("01"), bytes.fromhex("00")),
        ]),
    ],
    "big2-ps4_Shipping.elf": [
        ("Naughty Dog debug menu enabled (Uncharted 2 1.00/1.02)", [
            ("41 c6 86 ba 39 00 00 01", 7, bytes.fromhex("01"), bytes.fromhex("00")),
        ]),
    ],
    "big3-ps4_Shipping.elf": [
        ("Naughty Dog debug menu enabled (Uncharted 3 1.00/1.02)", [
            ("41 c6 86 ba 39 00 00 01", 7, bytes.fromhex("01"), bytes.fromhex("00")),
        ]),
    ],
}

# GitHub #108: the European copy (CUSA02344) contains the Japanese, Korean and Chinese text
# assets and fonts, but its regional SKU table clears those three language bits in the text
# availability mask (0x1cdcff -> bits 8/9/13 off), so the in-game language selector hides them.
# Set those bits in the CUSA02344 table entry for all three 1.02 executables. The pattern is the
# fixed part of that entry after its title-ID pointer and matches exactly once in each ELF; other
# regional entries have different values and are not touched. The voice/speech mask is unchanged,
# so this unlocks text/subtitles only (voice still comes from whatever packs are installed).
# UNCHARTED_LANGUAGE_UNLOCK=0: leave the retail regional mask unchanged.
LANGUAGE_MASK_PATCH = (
    "Uncharted regional copy: unlock Japanese, Korean and Chinese text languages (#108)", [
        ("02000000 01010100 12000000 ffdc1c00 01c01000", 12,
         bytes.fromhex("ffdc1c00"), bytes.fromhex("ffff1c00")),
    ],
)


def cheat_names(executable):
    """The cheats asked for (UNCHARTED_CHEATS, launcher -> Cheats)."""
    return [name for name in os.environ.get("UNCHARTED_CHEATS", "").replace(" ", "").split(",") if name]


CHEAT_PATCHES = {
    "eboot.bin": {"ammo": [
        (f"Uncharted 1 infinite ammo (reader {n})", [_ammo_reader(pattern, at)])
        for n, (pattern, at) in enumerate((("488d15caca8200 b101 803a00 75", 12),
                                           ("488d0d79673800 803900 75", 10),
                                           ("488d0d3a5b3800 803900 75", 10),
                                           ("488d0d0a023800 803900 75", 10)), 1)] + [
        # 19 Oct (user: "Infinite ammo was not working"): Drake's Fortune's own Infinite Ammo only
        # spares the reserve when reloading (0x345e40/0x345ec0); each shot still takes a round from
        # the magazine (0x346440: `dec [inventory + slot*0x30 + 0x440]`, skipped for weapons whose
        # definition says so). With the cheat on that decrement is gone: the magazine stays full.
        ("Uncharted 1 infinite ammo (magazine)",
         [("89f3 4989fe e8???????? 4885c0 741b 83b82801000000 7512 89d8 488d0440 48c1e004 "
           "41ff8c0640040000 5b415e5dc3", 34, bytes.fromhex("41ff8c0640040000"),
           bytes.fromhex("0f1f840000000000"))])]},
    "big2-ps4_Shipping.elf": {"ammo": [
        (f"Uncharted 2 infinite ammo (reader {n})", [_ammo_reader(pattern, at)])
        for n, (pattern, at) in enumerate((("488d0dbc8d6f00 80793a00 75", 11),
                                           ("488d0d63736f00 80793a00 75", 11),
                                           ("488d0d09436f00 80793a00 75", 11),
                                           ("488d0d98635600 80793a00 75", 11),
                                           ("488d0d3b635600 80793a00 75", 11),
                                           ("4c8d2d285f5600 41807d3a00 75", 12),
                                           ("e8fd3e2600 41807d3a00 75", 10)), 1)]},
}

UNLOCK_PATCHES = {
    "eboot.bin": [
        (f"Uncharted 1 chapter select unlocked ({copy})", [
            (f"e8{call} 4885c0 7411 8a08 888b302c0000 8a4001 8883322c0000", 18,
             bytes.fromhex("8a40018883322c0000"), bytes.fromhex("c683322c0000016690")),
        ]) for copy, call in (("1", "fe250000"), ("2", "f51d0000"))
    ] + [
        (f"Uncharted 1 Brutal difficulty unlocked ({copy})", [
            (f"e8{call} c683302c000001 c683312c000000", 12,
             bytes.fromhex("c683312c000000"), bytes.fromhex("c683312c000001")),
        ]) for copy, call in (("1", "ea3b0000"), ("2", "e1330000"))
    ],
    "big2-ps4_Shipping.elf": [
        ("Uncharted 2 chapter select unlocked", [
            ("833800 0f9583a02d0000 83780400 0f9583a22d0000", 10,
             bytes.fromhex("837804000f9583a22d0000"), bytes.fromhex("c683a22d0000010f1f4000")),
        ]),
        ("Uncharted 2 Brutal difficulty unlocked", [
            ("c683a02d000001 c683a12d000000 c683a22d000000", 7,
             bytes.fromhex("c683a12d000000"), bytes.fromhex("c683a12d000001")),
        ]),
    ],
    "big3-ps4_Shipping.elf": [
        ("Uncharted 3 chapter select unlocked", [
            ("833800 0f9583602c0000 83780400 0f9583622c0000", 10,
             bytes.fromhex("837804000f9583622c0000"), bytes.fromhex("c683622c0000010f1f4000")),
        ]),
        ("Uncharted 3 Brutal difficulty unlocked", [
            ("c683602c000001 c683612c000000 c683622c000000", 7,
             bytes.fromhex("c683612c000000"), bytes.fromhex("c683612c000001")),
        ]),
    ],
}

# Ultrawide (GitHub #20): the games keep a 16:9 camera's horizontal field of view at every aspect
# ratio and lose the top and bottom of the picture instead (Vert-). The render camera holds
# zoom = 1/tan(horizontal FOV / 2) and aspect = height/width (U2/U3 +0x254/+0x250, Drake's Fortune
# +0x294/+0x290); the projection (x scale zoom, y scale zoom/aspect) and the view frustum's culling
# planes are built from them. Where those read the zoom of a perspective camera it becomes
# zoom * min(1, aspect * 16/9): wider than 16:9 keeps the 16:9 picture's vertical view and shows
# more at the sides (Hor+), 16:9 and narrower views and square cameras are unchanged, and
# orthographic cameras keep their own branches. The zoom loads jump to small stubs in dead assert
# branches of the projection code (each now starts with int 0x41, so it still stops the game), and
# back. Applied only to render sizes wider than 16:9 (UNCHARTED_HOR_PLUS=0: never).
_GPR = {name: number for number, name in enumerate(
    ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
     "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"))}
_NOPS = {3: b"\x0f\x1f\x00", 4: b"\x0f\x1f\x40\x00", 5: b"\x0f\x1f\x44\x00\x00"}


def _vex_mem(op, dst, src, base, disp):
    """op xmm<dst>, xmm<src>, [base + disp32] (scalar single; vmovss: src 0): VEX 2-byte for
    rax..rdi, 3-byte for r8..r15, with the SIB byte that rsp/r12 as a base need."""
    reg = _GPR[base]
    modrm = bytes([0x80 | dst << 3 | (reg & 7)]) + (b"\x24" if reg & 7 == 4 else b"")
    if reg < 8:
        prefix = bytes([0xc5, 0x80 | (~src & 15) << 3 | 2])
    else:
        prefix = bytes([0xc4, 0xc1, (~src & 15) << 3 | 2])
    return prefix + bytes([op]) + modrm + struct.pack("<i", disp)


def _vex_rip(op, dst, src, at, target):
    """op xmm<dst>, xmm<src>, [rip -> target], the 8-byte instruction placed at `at`."""
    return bytes([0xc5, 0x80 | (~src & 15) << 3 | 2, op, dst << 3 | 5]) + struct.pack("<i", target - (at + 8))


def hor_plus_variant(pattern, zoom, aspect, sites, caves):
    """One patch variant: sites (offset, base register, xmm with the zoom, a free xmm) are
    `vmovss xmm, [base + zoom]` loads; caves (offset, size, original first bytes) are the dead
    assert branches that take the stubs. Offsets are from the start of the pattern's match (a
    cave may lie before it or in a neighbouring function: its original bytes are checked too)."""
    edits, cave_list = [], [list(cave) + [2] for cave in caves]  # + bytes used (after int 0x41)
    stubs = {}
    for offset, base, dst, free in sites:
        assert dst < 8 and free < 8 and dst != free
        length = len(_vex_mem(0x10, dst, 0, base, zoom))
        size = 21 + 2 * length
        cave = next(c for c in cave_list if c[3] + size + 8 <= c[1])
        stubs.setdefault(cave[0], []).append((cave[0] + cave[3], offset, base, dst, free, length))
        cave[3] += size
    for cave_offset, size, original, used in cave_list:
        if cave_offset not in stubs:
            continue
        k, one = cave_offset + used, cave_offset + used + 4
        code = b"\xcd\x41"
        for at, site, base, dst, free, length in stubs[cave_offset]:
            mul_at = at + 8
            min_at = mul_at + length
            jmp_at = min_at + 8 + length
            code += (_vex_rip(0x10, free, 0, at, k) +                     # vmovss free, [16/9]
                     _vex_mem(0x59, free, free, base, aspect) +           # vmulss free, free, [aspect]
                     _vex_rip(0x5d, free, free, min_at, one) +            # vminss free, free, [1.0]
                     _vex_mem(0x59, dst, free, base, zoom) +              # vmulss dst, free, [zoom]
                     b"\xe9" + struct.pack("<i", site + length - (jmp_at + 5)))  # jmp back
            edits.append((site, _vex_mem(0x10, dst, 0, base, zoom),
                          b"\xe9" + struct.pack("<i", at - (site + 5)) + _NOPS[length - 5]))
        edits.insert(0, (cave_offset, original, code + struct.pack("<ff", 16 / 9, 1.0)))
    return pattern, edits


HOR_PLUS_PATCHES = {
    # Render camera update 0x2c9660 (perspective: infinite far 0x2c982e, finite 0x2c9ac7) and its
    # frustum planes 0x2ca4ca (Drake's Fortune 1.02).
    "eboot.bin": [("Drake's Fortune ultrawide: wider view instead of a cropped one", [
        hor_plus_variant("c5fa108b98020000 c5fa109b90020000 c5fa109394020000 c5f857c0 c5f82ec2 7251",
                         0x294, 0x290,
                         [(0x10, "rbx", 2, 0), (0x2a9, "rbx", 3, 0), (0xcac, "rdi", 0, 1)],
                         [(0x22, 0x51, bytes.fromhex("c5fa115dc0c5fa1155d0")),
                          (0x2c1, 0x63, bytes.fromhex("c5fa114db0c5fa115dc0"))]),
    ])],
    # 0x9dc750 (infinite far 0x9dc8fe, finite 0x9dcb55), frustum planes 0x9dd41d (Uncharted 2 1.02).
    "big2-ps4_Shipping.elf": [("Uncharted 2 ultrawide: wider view instead of a cropped one", [
        hor_plus_variant("c5fa10ab58020000 c5fa109b50020000 c5fa10a354020000 c5f857c0 c5f82ec4 0f82b6000000",
                         0x254, 0x250,
                         [(0x10, "rbx", 4, 0), (0x267, "rbx", 4, 0), (0xb2f, "rdi", 0, 1)],
                         [(0x26, 0xb6, bytes.fromhex("488b055d16b9004885c0"))]),
    ]),
    # The water's planar reflection camera 0xc902b4 is square (aspect 1.0, so the camera update
    # leaves it alone) with the render camera's own zoom: it kept the 16:9 horizontal view, and
    # past the 16:9 edges the water sampled outside the reflection (streaks). Its zoom load takes
    # the render camera's (rdx) aspect instead; the stub goes in the dead assert branch 0xc90485.
    ("Uncharted 2 ultrawide: water reflections as wide as the view", [
        hor_plus_variant("c5fa108a54020000 c5f82815 ????????", 0x254, 0x250,
                         [(0, "rdx", 1, 2)],
                         [(0x1d1, 0x35, bytes.fromhex("488b05ecda8d004885c0"))]),
    ]),
    # Shadows past the 16:9 area (Uncharted 2): the culling frustums of the sun, rain and local
    # (flashlight, lamp) shadows are built from the render camera's own zoom and aspect, in
    # copies of the frustum-plane code (view-frustum.cpp MakeSunShadowViewFrustum 0xcccc90,
    # MakeRainShadowViewFrustum 0xccd080, MakeLocalShadowViewFrustum 0xccda70). With the 16:9
    # zoom their side planes stopped at the 16:9 picture: casters past it were culled from the
    # shadow maps, and shadows at the sides came and went as the camera turned. Their zoom loads
    # get the same zoom * min(1, aspect * 16/9); each stub goes in that function's own numPlanes
    # assert (UNCHARTED_UW_SHADOWS=0: not applied).
    ("Uncharted 2 ultrawide: sun shadows as wide as the view", [
        hor_plus_variant("c5fa10b350020000 c5fa10ab54020000 c4637904ce00", 0x254, 0x250,
                         [(0x8, "rbx", 5, 0)],
                         [(-0x194, 0x35, bytes.fromhex("488b0573128a004885c0"))]),
    ]),
    ("Uncharted 2 ultrawide: rain shadows as wide as the view", [
        hor_plus_variant("c5fa10ab50020000 c5fa10a354020000 c4637904c500", 0x254, 0x250,
                         [(0x8, "rbx", 4, 3)],
                         [(-0x124, 0x35, bytes.fromhex("488b05a50e8a004885c0"))]),
    ]),
    ("Uncharted 2 ultrawide: local light shadows as wide as the view", [
        hor_plus_variant("c4c17a10942454020000 c4c17a10ac2450020000", 0x254, 0x250,
                         [(0x0, "r12", 2, 5)],
                         [(0x183, 0x35, bytes.fromhex("488b05c6018a004885c0"))]),
    ]),
    # The scene view's GPU constants (0xcfcb00, called from the scene view setup 0xc901c0): two more copies of the frustum code and the normalized side planes
    # written into a constant buffer, for the render camera (r12) and a second view (r13). Same
    # zoom (a square view keeps its own: min(1, 1.0 * 16/9) = 1). Stubs in the function's two
    # SetConstantBuffers asserts and two of the neighbouring function 0xd01020's
    # (UNCHARTED_UW_VIEW_CONSTANTS=0: not applied).
    ("Uncharted 2 ultrawide: view constants as wide as the view (1)", [
        hor_plus_variant("c4c17a109c2454020000 c4417a10bc2450020000", 0x254, 0x250,
                         [(0x0, "r12", 3, 5)],
                         [(0x10e7, 0x38, bytes.fromhex("488b0549fa86004885c0"))]),
    ]),
    ("Uncharted 2 ultrawide: view constants as wide as the view (2)", [
        hor_plus_variant("c4c17a10842454020000 c57a100d???????? c5b25ec8", 0x254, 0x250,
                         [(0x0, "r12", 0, 1)],
                         [(0x2a24, 0x38, bytes.fromhex("488b0519da86004885c0"))]),
    ]),
    ("Uncharted 2 ultrawide: view constants as wide as the view (3)", [
        hor_plus_variant("c4c17a109d54020000 c4c17a10a550020000", 0x254, 0x250,
                         [(0x0, "r13", 3, 4)],
                         [(0x28d4, 0x35, bytes.fromhex("488b0504c486004885c0"))]),
    ]),
    ("Uncharted 2 ultrawide: view constants as wide as the view (4)", [
        hor_plus_variant("c4c17a108554020000 c5da5ec8", 0x254, 0x250,
                         [(0x0, "r13", 0, 1)],
                         [(0x2189, 0x35, bytes.fromhex("488b0568c186004885c0"))]),
    ])],
    # Infinite far 0x11c1107 (both of its paths), finite 0x11c11e1 and 0x11c1406, frustum planes
    # 0x11c1f21 (Uncharted 3 1.02).
    "big3-ps4_Shipping.elf": [("Uncharted 3 ultrawide: wider view instead of a cropped one", [
        hor_plus_variant("80bb6902000000 c5fa10a358020000 c5fa108b50020000 c5fa109354020000 0f840a020000",
                         0x254, 0x250,
                         [(0x17, "rbx", 2, 3), (0xf1, "rbx", 2, 0), (0x316, "rbx", 1, 0), (0xe31, "rdi", 0, 1)],
                         [(0x10d, 0x9f, bytes.fromhex("488b05b415a3004885c0")),
                          (0x32e, 0x65, bytes.fromhex("488b059313a3004885c0"))]),
    ]),
    # The scene view's GPU constants (Uncharted 3 copies of the Uncharted 2 sites above): their x
    # scale, still from the 16:9 zoom, made light shafts and lamp cones wrong past 16:9 (a flat,
    # cut-off wedge at the sides). The same zoom * min(1, aspect * 16/9); stubs in the
    # two SetConstantBuffers asserts (reached only through test rax, rax; js) at 0xf61248 and
    # 0xf63168 (UNCHARTED_UW_VIEW_CONSTANTS=0: not applied).
    ("Uncharted 3 ultrawide: view constants as wide as the view (1)", [
        hor_plus_variant("c4c17a10842454020000 c57a100d???????? c5b25ec8", 0x254, 0x250,
                         [(0x0, "r12", 0, 1)],
                         [(0xa1b, 0x35, bytes.fromhex("488b056955c9004885c0"))]),
    ]),
    ("Uncharted 3 ultrawide: view constants as wide as the view (2)", [
        hor_plus_variant("c4c17a10842454020000 c5da5ec8", 0x254, 0x250,
                         [(0x0, "r12", 0, 1)],
                         [(0x8ca, 0x35, bytes.fromhex("488b054936c9004885c0"))]),
    ])],
}


def hor_plus_patches(executable):
    """HOR_PLUS_PATCHES of the game, without the groups switched off in the environment."""
    skip = []
    if os.environ.get("UNCHARTED_UW_SHADOWS", "1") == "0":
        skip.append("shadows as wide as the view")
    if os.environ.get("UNCHARTED_UW_VIEW_CONSTANTS", "1") == "0":
        skip.append("view constants as wide as the view")
    return [patch for patch in HOR_PLUS_PATCHES.get(executable, [])
            if not any(text in patch[0] for text in skip)]


# HUD layout (all three games at 16:10; Uncharted 2 and 3 also ultrawide; launcher -> Display ->
# HUD; UNCHARTED_HUD = 16:9 | wide | stretch). The HUD and menus are laid out in a 1280x720 UI space
# that the game maps to the whole screen, so past 16:9 they were stretched to the sides and below
# 16:9 vertically. The runtime places each UI draw by its own horizontal and vertical extent
# (gpu/.../hud_layout.h; GOW3_HUD_ASPECT, GOW3_HUD_MODE): across the whole width it keeps the full
# width (fades, backdrops, full-width bars); across the whole height it keeps the full height
# (wipes, side panels); edge-touching draws stay anchored to that edge; the rest is drawn into the
# 16:9 area, in the middle or (wide, past 16:9 only) at the left/right screen edge when it lies
# wholly in that third. In game the HUD, subtitles and prompts are drawn over the finished frame
# (after the tonemap draw 484cdbf5, indexed draws into its target); menus into the display buffer
# after the frame copy (749bbec9). No game code is patched for it.
def hud_env_value(name, executable=None, default=""):
    """The started game's UNCHARTED_<name>_U1/U2/U3 value when the launcher set one, else the
    plain UNCHARTED_<name> (a probe run directly, or an older launcher)."""
    if executable in GAME_KEYS:
        value = os.environ.get(f"{name}_{GAME_KEYS[executable].upper()}")
        if value is not None:
            return value
    return os.environ.get(name, default)


def hud_mode(executable=None):
    """UNCHARTED_HUD: 16:9 (the default), wide or stretch (the game's own, stretched)."""
    mode = hud_env_value("UNCHARTED_HUD", executable, "16:9").strip().lower()
    return mode if mode in ("16:9", "wide", "stretch") else "16:9"


def hud_wide_aspect(executable=None):
    """UNCHARTED_HUD_WIDE_ASPECT: screen (the default), 21:9 or 32:9: the area the side elements of
    the wide HUD fill."""
    value = hud_env_value("UNCHARTED_HUD_WIDE_ASPECT", executable, "screen").strip().lower()
    return value if value in ("21:9", "32:9") else None


# The shaders the HUD placement keys on, per game: the tonemap pixel shader finishing the frame
# (the in-game HUD is drawn after it) and the frame-copy pixel shader. All three games share them
# (the upscaling and HDR paths already use the same hashes for Uncharted 3).
HUD_LAYOUT_SHADERS = {
    "eboot.bin": ("484cdbf5", "749bbec9"),
    "big2-ps4_Shipping.elf": ("484cdbf5", "749bbec9"),
    "big3-ps4_Shipping.elf": ("484cdbf5", "749bbec9"),
}
# Games whose HUD and menus the port places past 16:9 (Drake's Fortune: the 16:10 fitting only).
HUD_ULTRAWIDE_GAMES = {"big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"}
# Vertex shaders of HUD-pass draws that are not placed but scaled about their own centre
# (GOW3_HUD_SELF_SCALE_VS): Uncharted 3's aiming reticle and pickup rings (ce096b7c) hold final
# NDC positions that the game widens by the screen's aspect itself, on top of the HUD layer's
# stretch.
HUD_SELF_SCALE_VS = {"big3-ps4_Shipping.elf": "ce096b7c"}


def hud_layout(executable, width, height):
    """The HUD mode the runtime applies at this render size, or None (16:9 or narrower, stretch,
    or ultrawide outside Uncharted 2 and 3, which the launcher HUD setting covers). At 16:10 all
    three games fit their 16:9 UI into the centred 16:9 area instead of stretching it vertically;
    wide has no horizontal squeeze to split there, so it becomes 16:9, while stretch keeps the
    game's own stretch."""
    mode = hud_mode(executable)
    aspect = width / height
    if mode == "stretch" or abs(aspect - 16 / 9) <= 0.01:
        return None
    if aspect > 16 / 9:
        return mode if executable in HUD_ULTRAWIDE_GAMES else None
    return "16:9" if mode == "wide" else mode


PATCHES = {
    "eboot.bin": EBOOT_PATCHES,
    "big2-ps4_Shipping.elf": [GPU_WAIT_PATCH],
    "big3-ps4_Shipping.elf": [GPU_WAIT_PATCH],
}
EXECUTABLES = tuple(PATCHES)
# Exit code of sceSystemServiceLoadExec (runtime_services.c): the game asked for another
# executable of the Collection; GOW3_LOADEXEC_FILE holds its /app0 path and arguments.
LOADEXEC_EXIT = 30


def job_sleep_enabled(executable=None):
    """JOB_SLEEP_PATCHES: on unless UNCHARTED_JOB_SLEEP=0 (launcher: Idle game threads -> Spin).
    Spinning job threads starve 4-6 core CPUs (GPU thread 5% of a core), heat laptops and, on a
    16-core desktop, used about 4 more cores for 2% fewer FPS.
    1 Nov 2026 (GitHub #274: Uncharted 1 uneven although the frame times looked flat; a player found
    Spin fixed it): each sleeping worker wakes a little late, which makes the game's own job timing
    uneven. Measured on the desktop (U1, full CPU): Spin 0.1% low 64 -> 110 FPS, worst frame 18.4 ->
    9.4 ms. auto (the default): Spin when the CPU has at least JOB_SPIN_MIN_THREADS hardware
    threads for this game, Sleep below and in games without an entry (4-core CPUs fall to ~5 FPS
    with Spin)."""
    value = os.environ.get("UNCHARTED_JOB_SLEEP", "auto").strip().lower()
    if value in ("0", "off", "no", "spin"):
        return False
    if value == "auto":
        game = GAME_KEYS.get(executable or "", "")
        minimum = JOB_SPIN_MIN_THREADS.get(game)
        return minimum is None or host_hardware_threads() < minimum
    return True


# 1 Nov 2026 (#274, analysis/optimization-1028/runs/js-*): Spin helps with many CPUs (U1 0.1% low
# 64 -> 110 FPS on 16 threads). On 8 threads (4 cores x 2) U1 still gains a lot (the jerky camera:
# 0.1% low 59 -> 109 FPS, 13 hitches a minute -> 0) while U2 and U3 lose (U2 1% low 105 -> 83);
# on 4 threads Spin starves the game (U2 85 -> 4.5 FPS, U3 119 -> 5.9). Auto: Spin from 8 logical
# CPUs in Uncharted 1. Uncharted 2 and 3 keep Sleep (0.8.0): nothing measured a gain from Spin
# there (8 threads: U2 1% low 105 -> 83; 17 Oct, 16 cores: about 2% fewer FPS).
JOB_SPIN_MIN_THREADS = {"u1": 8}


def host_hardware_threads():
    """Logical processors this process may run on (its affinity mask; the game inherits it)."""
    if os.name == "nt":
        import ctypes
        process, system = ctypes.c_size_t(), ctypes.c_size_t()
        kernel32 = ctypes.windll.kernel32
        kernel32.GetCurrentProcess.restype = ctypes.c_void_p
        if kernel32.GetProcessAffinityMask(ctypes.c_void_p(kernel32.GetCurrentProcess()),
                                           ctypes.byref(process), ctypes.byref(system)) and process.value:
            return bin(process.value).count("1")
    elif hasattr(os, "sched_getaffinity"):
        return len(os.sched_getaffinity(0))
    return os.cpu_count() or 8


def job_worker_count():
    """UNCHARTED_JOB_WORKERS=<1..6> | auto | 0/off (the engine's own 6). Threads work 28 Oct 2026
    (analysis/optimization-1028/THREADS.md): the job manager's init parameters (U2 0x5766e8, U1
    0x126543, U3 0x5acd80/0x5ad750, `mov qword [rbp-0x68], 6`) ask for six NdJobWorkerThreads, one
    per PS4 game core (affinity 1 << i, priority 767). auto: the host's hardware threads minus two
    (the GPU command thread and the game's main/submission threads), 2..6."""
    value = os.environ.get("UNCHARTED_JOB_WORKERS", "0").strip().lower()
    if value in ("", "0", "off", "no"):
        return 0
    if value == "auto":
        return max(2, min(6, host_hardware_threads() - 2))
    try:
        return max(1, min(6, int(value)))
    except ValueError:
        return 0


def job_worker_patches(executable, count):
    """The job manager's worker count (6) in its init parameters; Uncharted 3 has two init sites
    (the same code with r13/r15)."""
    tail = "48c7458800080000 48c7459000040000 48c74598"
    new = bytes([count])
    description = f"job workers: {count} instead of 6 (UNCHARTED_JOB_WORKERS)"
    if executable == "big3-ps4_Shipping.elf":
        return [(description + f" (site {i})", [(f"4c89{reg}68ffffff 48899d70ffffff " + tail + " 06000000 48c745a0", 34, b"\x06", new)])
                for i, reg in enumerate(("ad", "bd"))]
    return [(description, [(tail + " 06000000 48c745a0 80000000", 20, b"\x06", new)])]


def u3_exposure_bias():
    """UNCHARTED_U3_EXPOSURE=<EV> (launcher: Uncharted 3 exposure; 0 = the game's own): GitHub
    #199/#195/#204/#212, Uncharted 3 too bright on some RTX 30/40 PCs, not on the test PC."""
    try:
        bias = float(os.environ.get("UNCHARTED_U3_EXPOSURE", "0").strip() or 0)
    except ValueError:
        return 0.0
    return max(-2.0, min(1.0, bias)) if abs(bias) >= 0.05 else 0.0


def u3_exposure_patch(bias):
    """Uncharted 3 1.02's tonemap constants (pavlikdcx's patch in GitHub #199): the filmic exposure
    bias, read from the render settings at [rbx+0x72c] on two paths (image 0xed9d30 / 0xed9d49),
    gets <bias> EV more before the tonemap. Main path: the load jumps to a stub in the code
    segment's zero padding (image 0x1648800) that adds the bias; second path: its add of -0.5
    (shared constant 0x144b3b8) reads our own (-0.5 + bias) instead."""
    pattern = "c5fa10932c070000 c5f057c9 c5fa100570165700 e9d1000000 c5fa10832c070000 c5fa58055f165700"
    cave = 0x1648800 - 0xed9d30  # from the pattern's start
    stub = bytes.fromhex("c5fa10932c070000")                                    # vmovss xmm2, [rbx+0x72c]
    stub += bytes.fromhex("c5ea5815") + struct.pack("<i", 0x40 - (len(stub) + 8))  # vaddss xmm2, xmm2, [cave+0x40]
    stub += bytes.fromhex("c5f057c9")                                           # vxorps xmm1, xmm1, xmm1
    stub += b"\xe9" + struct.pack("<i", 12 - (cave + len(stub) + 5))            # jmp back (pattern + 12)
    stub = stub.ljust(0x40, b"\xcc") + struct.pack("<ff", bias, -0.5 + bias)
    jump = b"\xe9" + struct.pack("<i", cave - 5) + b"\x90" * 7
    second = struct.pack("<i", (cave + 0x44) - (0x21 + 8))                       # disp of the 2nd path's add
    return (f"Uncharted 3 exposure {bias:+.2f} EV (UNCHARTED_U3_EXPOSURE)", [
        (pattern, [(0, bytes.fromhex("c5fa10932c070000c5f057c9"), jump),
                   (cave, bytes(len(stub)), stub),
                   (0x25, bytes.fromhex("5f165700"), second)]),
    ])


def apply_patches(image, patches):
    data = bytearray(image.read_bytes())
    for description, variants in patches:
        for variant in variants:
            pattern = variant[0]
            found = [match.start() for match in pattern_regex(pattern).finditer(data)]
            if len(found) != 1:
                continue
            if len(variant) == 2:  # several changes: all of them, or none if any bytes differ
                edits = [(found[0] + offset, original, replacement) for offset, original, replacement in variant[1]]
                if any(data[at:at + len(original)] != original for at, original, _ in edits):
                    continue
                for at, _, replacement in edits:
                    data[at:at + len(replacement)] = replacement
                print(f"Patched: {description} (image offset {found[0]:#x}, {len(edits)} changes)")
                break
            _, offset, original, replacement = variant
            at = found[0] + offset
            if data[at:at + len(original)] != original:
                raise SystemExit(f"Patch '{description}': unexpected bytes at {at:#x}")
            data[at:at + len(replacement)] = replacement
            print(f"Patched: {description} (image offset {at:#x})")
            break
        else:
            # An unknown game version: start without it.
            print(f"Patch '{description}' NOT applied: no variant matches this game version")
    image.write_bytes(data)


def game_executable():
    """The runtime as Uncharted.exe (Task Manager, Windows' graphics settings and overlays show
    this name), copied from the build output whenever that is newer."""
    built = ROOT / "gow3_pc/out/gow3-probe.exe"
    game_exe = ROOT / "gow3_pc/out/Uncharted.exe"
    if os.environ.get("UNCHARTED_TEST_PROBE_EXE") == "1":  # test: not under the game's name
        return built
    # Tests of another build (UNCHARTED_PROBE_EXE=<file>) run it as Uncharted.exe and leave the
    # deployed build alone; any difference to the deployed build (not only a newer one) is copied
    # back at the next normal start.
    if override := os.environ.get("UNCHARTED_PROBE_EXE"):
        built = Path(override)
    try:
        built_stat = built.stat()
        if not game_exe.exists() or built_stat.st_mtime != game_exe.stat().st_mtime or \
                built_stat.st_size != game_exe.stat().st_size:
            shutil.copy2(built, game_exe)
    except OSError as error:  # still running from a previous start: use the build output
        print(f"Using {built.name}: {error}")
        return built
    return game_exe


def game_window_icon(game):
    """The game's own icon (sce_sys/icon0.png) as a BMP for the window (SDL loads only BMP)."""
    icon = ROOT / "launcher/assets/window_icon.bmp"
    if icon.exists():
        return icon
    try:
        from PIL import Image
        icon.parent.mkdir(parents=True, exist_ok=True)
        Image.open(game / "sce_sys/icon0.png").convert("RGB").resize((64, 64)).save(icon)
        return icon
    except Exception as error:  # Pillow missing or no icon: the default icon stays
        print(f"No window icon: {error}")
        return None


# Render resolution (Drake's Fortune). The engine's display settings (constructors and the
# 1080p/720p mode switch, all within ~0x700 bytes) store the size in several fields: display
# and render size (+0x08/+0x18/+0x24/+0x38), aspect, tile grid (+0x40 = width/8, +0x44 =
# height/4, as the engine's own SetResolution computes them) and a larger size at +0x30/+0x34
# (2560x1216 at 1080p), scaled with the rest. UNCHARTED_RESOLUTION=<width>x<height>.
class ResolutionTooLarge(Exception):
    pass


# Drake's Fortune above what its GPU area holds: these 16:9 sizes in turn (width/8, height/4 whole).
U1_FALLBACK_SIZES = [(3200, 1800), (2880, 1620), (2560, 1440), (1920, 1080)]


def resolution_patch(data, width, height, move=True):
    import re
    # mov [rdi/rax+8],1920; mov [rdi/rax+0xc],1080 (1.00 starts with rdi, 1.02 with rax)
    anchor = pattern_regex("c7 ?? 08 80070000 c7 ?? 0c 38040000")
    match = anchor.search(data)
    if not match:
        raise SystemExit("Resolution patch: display settings code not found")
    first = match.start()
    start, end = first - 0x40, first + 0x800
    region = bytearray(data[start:end])
    stores = [
        (0x08, 1920, width), (0x18, 1920, width), (0x24, 1920, width), (0x38, 1920, width),
        (0x0c, 1080, height), (0x1c, 1080, height), (0x28, 1080, height), (0x3c, 1080, height),
        (0x40, 240, width // 8), (0x44, 270, height // 4),
        (0x30, 2560, 2560 * width // 1920), (0x34, 1216, 1216 * height // 1080),
    ]
    # Diagnostics: UNCHARTED_RES_KEEP=<hex field offsets> leaves those fields at 1080p.
    keep = {int(v, 16) for v in os.environ.get("UNCHARTED_RES_KEEP", "").replace(",", " ").split()}
    stores = [store for store in stores if store[0] not in keep]
    changed = 0
    for base in (0x47, 0x40):  # [rdi+disp] and [rax+disp]
        for disp, old, new in stores:
            old_bytes = bytes([0xc7, base, disp]) + old.to_bytes(4, "little")
            new_bytes = bytes([0xc7, base, disp]) + new.to_bytes(4, "little")
            changed += region.count(old_bytes)
            region[:] = region.replace(old_bytes, new_bytes)
    packed_old = bytes.fromhex("48b8") + (1920).to_bytes(4, "little") + (1080).to_bytes(4, "little")
    packed_new = bytes.fromhex("48b8") + width.to_bytes(4, "little") + height.to_bytes(4, "little")
    changed += region.count(packed_old)
    region[:] = region.replace(packed_old, packed_new)
    data[start:end] = region
    # The screen wipe of Uncharted 2 and 3 (menus, loading: black bands sweeping left to right)
    # is drawn in the 1280x720 UI space, but from the render size: its bands end at the render
    # height (a quarter short at 540p) and it crosses the render width plus 600. Its code
    # (lea rax,[display]; mov ecx,[rax+8]; mov eax,[rax+0xc]; vcvtsi2ss xmm0,xmm0,rax) takes the
    # PlayStation 4's 1920x1080 instead: mov ecx,1920; mov eax,1080.
    wipe = [match.start() for match in pattern_regex("48 8d 05 ???????? 8b 48 08 8b 40 0c c4 e1 fa 2a c0").finditer(data)]
    if len(wipe) == 1:
        data[wipe[0]:wipe[0] + 13] = bytes.fromhex("b9 80070000 b8 38040000 0f1f00")
        print(f"Patched: screen wipe in the PS4's 1920x1080 (image offset {wipe[0]:#x})")
    elif wipe:  # (Drake's Fortune has no such code)
        print(f"Screen wipe patch NOT applied: {len(wipe)} matches in this game version")
    # The render targets come from a fixed "Render Target Heap" (497 MiB at 1080p) inside the
    # 2988 MiB GPU (garlic) block of the engine's memory table; both grow with the pixel count
    # (+10%), and the direct memory reported to the game by the same amount (GOW3_DMEM_MB).
    mib = 1 << 20
    factor = max(1.0, width * height / (1920 * 1080))

    def table_entry(entry_id, parent, align, min_size):
        """The memory table entry (id, parent, size, alignment, 0) by structure; sizes differ per game."""
        found = []
        key = struct.pack("<II", entry_id, parent)
        at = data.find(key)
        while at >= 0:
            size, entry_align, pad = struct.unpack_from("<QQQ", data, at + 8)
            if entry_align == align and pad == 0 and size >= min_size:
                found.append((at, size))
            at = data.find(key, at + 1)
        if len(found) != 1:
            raise SystemExit(f"Resolution patch: memory table entry {entry_id:#x} found {len(found)} times")
        return found[0]

    # Memory areas (a table entry's second field is the context it lies in): entry 2 = CPU
    # ("onion", context 5) and entry 3 = GPU ("garlic", context 6). An area holds at most 4096 MiB
    # (MemoryArea keeps one physical page id per MiB in a 4096-entry array), so above ~1620p the
    # Render Target Heap moves to the CPU area; on PC both areas are the same memory. There it is
    # created before the level and animation heaps (0x82, 0x80) and pushes them up by its size,
    # past 2 GiB. Uncharted 2 and 3 don't mind; Drake's Fortune can't address them there: its
    # offset pointers (BP/Shared TGenericOffsetPtr.h GenerateOffset) cover [0, 2 GiB) (its own
    # image: rodata strings are encoded too) and [0x1000000000, +2 GiB) ("offsetTableIndex != -1"
    # assert at 4K, pointer 0x10e92cbd1c). Context 8 (on-demand direct memory) doesn't take the
    # heap (null heap at boot). So Drake's Fortune stops where the GPU area is full (move=False).
    onion_at, onion_old = table_entry(2, 2, 0x100000, 0x40000000)
    garlic_at, garlic_old = table_entry(3, 2, 0x100000, 0x80000000)
    heap_at, heap_old = table_entry(0x85, 6, 0x80, 0x10000000)       # Render Target Heap
    rt_at, rt_old = table_entry(0x84, 6, 0x80, 0x4000000)            # Render Target
    step = 64 * mib  # the engine's direct memory blocks are large-page multiples

    def layout(margin):
        def grown(old):
            return old + (-(-int(old * (factor * margin - 1)) // step) * step if factor > 1 else 0)

        heap_new, rt_new = grown(heap_old), grown(rt_old)
        onion_new, garlic_new, heap_context = onion_old, garlic_old + (heap_new - heap_old) + (rt_new - rt_old), 6
        if garlic_new >= area_limit:
            if not move:
                raise ResolutionTooLarge(f"{width}x{height}: the render targets don't fit the GPU area")
            # Area sizes must be whole MiB (MemoryArea::Initialize asserts): the moved heap is
            # rounded up, and the GPU area's rounding goes to the other render target heap.
            heap_new = -(-heap_new // step) * step
            onion_new = onion_old + heap_new
            rest = garlic_old - heap_old - rt_old
            garlic_new = -(-(rest + rt_new) // step) * step
            rt_new = garlic_new - rest
            heap_context = 5
        # Uncharted 3 1.02 maps its CPU area 100 MiB larger than the table says (4132 MiB at 4K
        # wrapped to 36 MiB, "HeapArena::Allocate: out of memory"): keep 128 MiB below the limit.
        if onion_new + headroom >= area_limit or garlic_new >= area_limit:
            raise ResolutionTooLarge(f"{width}x{height} needs more memory than the game's areas hold")
        return heap_new, rt_new, onion_new, garlic_new, heap_context

    # The render target heaps grow with the pixel count plus 10%, less when that doesn't fit.
    area_limit, headroom = 4096 * mib, 128 * mib
    for margin in (1.1, 1.05, 1.0):
        try:
            heap_new, rt_new, onion_new, garlic_new, heap_context = layout(margin)
            break
        except ResolutionTooLarge:
            if margin == 1.0:
                raise
    extra = (onion_new - onion_old) + (garlic_new - garlic_old)
    struct.pack_into("<IIQ", data, heap_at, 0x85, heap_context, heap_new)
    struct.pack_into("<Q", data, rt_at + 8, rt_new)
    struct.pack_into("<Q", data, onion_at + 8, onion_new)
    struct.pack_into("<Q", data, garlic_at + 8, garlic_new)
    # The memory table check (ValidateContext: lea rsi,[rbp-0x20 or -0x30]; movabs rdx,<total>)
    # expects the direct memory blocks (context 2) to add up to 4608 MiB.
    total_check = pattern_regex("488d75 ?? 48ba 0000002001000000")
    found = [m.start() for m in total_check.finditer(data)]
    if len(found) != 1:
        raise SystemExit(f"Resolution patch: memory total check found {len(found)} times")
    data[found[0] + 6:found[0] + 14] = (0x120000000 + extra).to_bytes(8, "little")
    print(f"Patched: render resolution {width}x{height} ({changed} stores; render target heaps "
          f"{heap_new // mib} + {rt_new // mib} MiB, the first in the {'CPU' if heap_context == 5 else 'GPU'} area)")
    return extra // mib


GAME_KEYS = {"eboot.bin": "u1", "big2-ps4_Shipping.elf": "u2", "big3-ps4_Shipping.elf": "u3"}


def find_update(game):
    """The game's update (e.g. 1.02, extracted from its PKG): UNCHARTED_UPDATE (a folder, or 0 for
    none), else a folder next to the game's named like it plus -patch/-update (any case), with or
    without uroot. The rules live in gow3_pc/scripts/game_folder.py, shared with the launcher and the
    installer (#3)."""
    chosen = os.environ.get("UNCHARTED_UPDATE", "")
    sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
    try:
        from game_folder import find_update as find_update_in
        update = find_update_in(game, chosen)
    finally:
        sys.path.pop(0)
    if chosen and chosen != "0" and not update:
        print(f"UNCHARTED_UPDATE={chosen} holds no eboot.bin and sce_sys; starting without it")
    return update


def launcher_stop_requested(path):
    """True when the launcher's Stop button asked this run to end (its stop file exists)."""
    return bool(path) and Path(path).exists()


def end_game_process(process):
    """Ends the game process (and its children) for a Stop request, leaving this wrapper alive so
    its finally blocks can remove the temporary view. The launcher's fallback still kills the
    whole tree if the wrapper does not answer."""
    if os.name == "nt":
        try:
            subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except OSError:
            pass
    if process.poll() is None:
        try:
            process.kill()
        except OSError:
            pass


def wait_for_game_exit(process, seconds=0, stop_file=""):
    """Wait for the game process. Returns (timed_out, stopped): a timeout kills the game as before;
    a Stop request from the launcher ends only the game process, so the caller's cleanup runs."""
    deadline = time.monotonic() + seconds if seconds else None
    while True:
        if process.poll() is not None:
            return False, False
        if launcher_stop_requested(stop_file):
            end_game_process(process)
            return False, True
        if deadline is not None and time.monotonic() >= deadline:
            process.kill()
            return True, False
        try:
            process.wait(timeout=0.1)
            return False, False
        except subprocess.TimeoutExpired:
            pass


def sfo_value(game, key):
    try:
        sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
        from patches import game_sfo
        return game_sfo(game).get(key)
    except Exception:
        return None
    finally:
        sys.path.pop(0)


def game_version(game, fallback=None):
    """APP_VER of a game or update folder, or None. The rules live in gow3_pc/scripts/game_folder.py,
    shared with the launcher and the installer (#3): param.sfo first, 01.02/01.00 from the Uncharted 2
    executables when they say otherwise, and `fallback` for a folder without param.sfo."""
    sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
    try:
        from game_folder import app_version
        return app_version(game, fallback)
    finally:
        sys.path.pop(0)


def view_places(game):
    """Where a game+update view may be made: always under our data folder; on a normal start
    (not under RecompLauncher's data contract) also beside the game's drive, where links work."""
    places = [analysis_dir() / "views"]
    if Path(game.anchor).resolve() != Path(ROOT.anchor).resolve() and not os.environ.get("RECOMPLAUNCHER_DATA"):
        places.insert(0, game.parent.parent / ".uncharted-views")
    return places


def game_view(game, update):
    """The game with its update laid over it, as a folder of links (gow3_pc/scripts/game_update.py).
    It is made on the game's drive when possible: file links can't cross drives (else copies)."""
    # The scripts folder stays on the path for the calls too: create_view imports patches when it runs.
    sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
    try:
        from game_update import create_view, remove_stale_views
        for place in view_places(game):
            try:
                # STOP kills this process without its finally (#387): views whose owner is gone go now.
                remove_stale_views(place)
                return create_view(game, update, place)
            except OSError as error:
                print(f"Game view in {place} failed: {error}")
    finally:
        sys.path.pop(0)
    raise SystemExit("Could not combine the game and its update")


def boot_view(base, update):
    """For drives that hold no links (exFAT, FAT32): copies of the files the prepare scripts read
    (the executables, sce_module, sce_sys), the update's over the game's, in analysis/views
    (about 90 MB, copied again only when a source changes). The runtime reads the update over
    the game itself (--app0-overlay)."""
    chosen = {}
    executables = {name.lower() for name in GAME_KEYS}
    for layer in (base, update):  # the update last: its files win
        for entry in layer.iterdir():
            if entry.is_file() and entry.name.lower() in executables:
                chosen[entry.name.lower()] = (entry.name, entry)
            elif entry.is_dir() and entry.name.lower() in ("sce_module", "sce_sys"):
                for path in entry.rglob("*"):
                    if path.is_file():
                        relative = path.relative_to(layer)
                        chosen[str(relative).lower()] = (str(relative), path)
    title, version = sfo_value(update, "TITLE_ID") or "game", sfo_value(update, "APP_VER") or "update"
    view = analysis_dir() / "views" / f"boot-{title}-{version}"
    for relative, source in chosen.values():
        dest = view / relative
        wanted = source.stat()
        try:
            current = dest.stat()
            # FAT32 keeps write times in 2-second steps.
            if current.st_size == wanted.st_size and abs(current.st_mtime - wanted.st_mtime) <= 2:
                continue
        except OSError:
            pass
        dest.parent.mkdir(parents=True, exist_ok=True)
        # copyfile, not copy2: a read-only source attribute would make the next refresh fail.
        shutil.copyfile(source, dest)
        os.utime(dest, ns=(wanted.st_atime_ns, wanted.st_mtime_ns))
    return view


def ini_value(path, key, default):
    try:
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.split("=", 1)[0].strip() == key and "=" in line:
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return default


def apply_upscaling_launch_env(env, render_size, output, width, height):
    """Set the runtime's resolution env from the launcher's launch sizes; return a log line.

    `render_size` is the guest's own render size, `width`/`height` the chosen display size
    and `output` the UNCHARTED_OUTPUT_RES target (empty when no scaling was selected at
    launch). The live scene-preset path keeps the guest at its native size (no
    GOW3_RENDER_RES) and records that native size in GOW3_OUTPUT_RES even when the launch
    upscaler is not temporal: the in-game menu can switch to a temporal upscaler later, and
    the live proxies need the actual native size as their base (SDR and HDR; the HDR native
    composite path is applied afterwards).
    """
    if "x" not in output and render_size != (width, height):
        # Drake's Fortune above the size it can render at: that size is upscaled to the one
        # chosen, with FSR 1 unless a temporal upscaler is chosen (the presets' FSR 1 to the
        # screen before).
        output = f"{width}x{height}"
        env.setdefault("GOW3_FSR1", "1")
    if env.get("UNCHARTED_TEMPORAL_AA", "1") == "0":
        return None
    if "x" not in output:
        # No upscale target at launch: the guest stays at its native size. Record it so a
        # later in-game switch to a temporal upscaler uses live presets at that native size.
        env["GOW3_OUTPUT_RES"] = f"{render_size[0]}x{render_size[1]}"
        return (f"Upscaling: live scene presets available at {render_size[0]}x{render_size[1]} "
                "(native guest targets, preset switches in game)")
    out_w, out_h = (int(value) for value in output.split("x"))
    if out_w > render_size[0] or out_h > render_size[1]:
        env["GOW3_RENDER_RES"] = f"{render_size[0]}x{render_size[1]}"
        env["GOW3_OUTPUT_RES"] = f"{out_w}x{out_h}"
        env.setdefault("GOW3_UI_COMPOSITE_PS", "749bbec9")
        # The tonemap draw finishing the frame: Uncharted 3 draws world-anchored prompts
        # into its target after it, so the upscale runs at the draw after it.
        env.setdefault("GOW3_UI_TONEMAP_PS", "484cdbf5")
        return f"Upscaling: {render_size[0]}x{render_size[1]} -> {out_w}x{out_h}"
    if (out_w, out_h) == render_size:
        # Live scene presets: the guest and all its targets stay at the output size; the
        # runtime renders the scene into host proxies scaled by the live Quality preset and
        # upscales back into the scene color at the same output size (no GOW3_RENDER_RES, so
        # TemporalUpscaler does not take the fixed composite path).
        env["GOW3_OUTPUT_RES"] = f"{out_w}x{out_h}"
        return (f"Upscaling: live scene presets available at {out_w}x{out_h} "
                "(native guest targets, preset switches in game)")
    return None


def run_once(args, executable, guest_args, loadexec):
    base = args.game.resolve()
    update = find_update(base)
    if not update:
        version = game_version(base)
        if version and version < "01.02":
            title = base.parent if base.name.lower() == "uroot" else base
            print(f"Game version {version} without update 1.02: the fixes written for 1.02 are skipped "
                  f"(the patches marked NOT applied). Extract update 1.02 next to the game folder as "
                  f"{title.name}-patch.")
        return run_game(args, base, executable, guest_args, loadexec)
    update_version = game_version(update, fallback=game_version(base))
    print(f"Update {update_version or '?'}: {update}")
    if update_version and update_version < "01.02":
        print(f"The update folder holds version {update_version} executables (its param.sfo says "
              f"otherwise): the fixes written for 1.02 are skipped. Extract update 1.02 again.")
    try:
        if os.environ.get("UNCHARTED_TEST_OVERLAY") == "1":  # test: the drive-without-links path
            raise SystemExit("UNCHARTED_TEST_OVERLAY=1")
        view = game_view(base, update)
    except SystemExit as error:
        # exFAT/FAT32 drives (USB sticks) hold no links ([WinError 1] Incorrect function): the
        # runtime lays the update over the game itself, and the prepare scripts read copies of
        # the few files they need.
        print(f"{error}: the runtime lays the update over the game instead (drive without links)")
        try:
            boot = boot_view(base, update)
        except OSError as copy_error:
            print(f"Update files not copied ({copy_error}): starting the game without its update")
            return run_game(args, base, executable, guest_args, loadexec)
        return run_game(args, boot, executable, guest_args, loadexec, app0=base, overlays=[update])
    try:
        return run_game(args, view, executable, guest_args, loadexec)
    finally:
        sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
        try:
            from game_update import remove_view
            remove_view(view)
        except OSError as error:
            print(f"Game view {view} not removed: {error}")
        finally:
            sys.path.pop(0)


def prepare_copy(args):
    """Windowless setup for launchers (RecompLauncher --prepare): run the preparation scripts for
    every executable in the player's copy, through the same update view a normal start uses.
    Prints "progress <0-1> <text>" lines and returns 0 when ready, else 1 with a last stderr line."""
    base = args.game.resolve()
    if not (base / "eboot.bin").is_file() or not (base / "sce_sys" / "param.sfo").is_file():
        print(f"wrong-input game {base} has no eboot.bin and sce_sys/param.sfo "
              "(choose the dumped CUSA02344 folder)", file=sys.stderr)
        return 1
    update = find_update(base)
    game, view = base, None
    if update:
        try:
            if os.environ.get("UNCHARTED_TEST_OVERLAY") == "1":
                raise SystemExit("UNCHARTED_TEST_OVERLAY=1")
            view = game_view(base, update)
            game = view
        except (SystemExit, ValueError):
            try:
                game = boot_view(base, update)
            except OSError as error:
                print(f"Could not read the update files: {error}", file=sys.stderr)
                return 1
    try:
        titles = {"u1": "Drake's Fortune", "u2": "Among Thieves", "u3": "Drake's Deception"}
        missing = [name for name in GAME_KEYS if not (game / name).is_file()]
        if missing:
            print(f"wrong-input game {base} is missing {', '.join(missing)} "
                  "(incomplete Collection dump; all three games are needed)", file=sys.stderr)
            return 1
        executables = list(GAME_KEYS)
        for index, executable in enumerate(executables):
            print(f"progress {index / len(executables):.2f} Preparing {titles[GAME_KEYS[executable]]}",
                  flush=True)
            try:
                prepare_scripts(game, executable, output_dir(args, executable), capture=True)
            except PrepareError as error:
                print(f"Could not prepare {titles[GAME_KEYS[executable]]}: {error}", file=sys.stderr)
                return 1
        print("progress 1.00 Game files ready", flush=True)
        return 0
    finally:
        if view:
            sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
            try:
                from game_update import remove_view
                remove_view(view)
            except OSError as error:
                print(f"Game view {view} not removed: {error}", file=sys.stderr)
            finally:
                sys.path.pop(0)


def hang_watchdog(process, log_path, dumps, seconds, reports):
    """Freeze report: the runtime logs a Frame stats line every 5 s while frames are shown. With
    none for `seconds` while the game runs, every thread's stack goes to hang-<time>.txt beside the
    log (tools/hang_report.py; small enough to attach to an issue; appended to `reports`) and, in
    the source tree or with UNCHARTED_HANG_DUMP=1, a minidump to dumps/ (hundreds of MB; the newest
    2 stay). Once per freeze; frames coming back re-arm it. Long-session freezes left no trace
    before: the log just stopped. (Not written into the log itself: the game writes it through its
    own file position, over anything appended meanwhile.)"""
    import re
    import hang_report
    position, last_frame, armed, seen, guest_base = 0, time.monotonic(), True, False, None
    while process.poll() is None:
        time.sleep(2)
        try:
            with open(log_path, "rb") as log:
                log.seek(position)
                chunk = log.read()
                position += len(chunk)
        except OSError:
            continue
        if guest_base is None and (found := re.search(rb"Guest image base: ([0-9a-fA-F]+)", chunk)):
            guest_base = int(found.group(1), 16)
        if b"Frame stats" in chunk:
            last_frame, armed, seen = time.monotonic(), True, True
            continue
        if not (seen and armed) or time.monotonic() - last_frame < seconds or process.poll() is not None:
            continue
        armed = False
        stamp = time.strftime("%Y%m%d-%H%M%S")
        lines = [f"Hang watchdog: no new frame for {seconds} s (game frozen) at {stamp}; stacks of every thread:"]
        started = time.monotonic()
        try:
            lines += hang_report.thread_report(process, guest_base)
        except Exception as error:  # the report must never take the launcher down
            lines.append(f"  (thread report failed: {error})")
        lines.append(f"(report took {time.monotonic() - started:.1f} s)")
        if os.environ.get("UNCHARTED_HANG_DUMP", "0" if (ROOT / "VERSION").exists() else "1") == "1":
            dumps.mkdir(parents=True, exist_ok=True)
            for old in sorted(dumps.glob("hang-*.dmp"))[:-1]:  # with the new one, the newest 2 stay
                old.unlink(missing_ok=True)
            dump = dumps / f"hang-{stamp}.dmp"
            try:
                lines.append(f"Hang watchdog: minidump {dump}" if hang_report.write_minidump(process, dump)
                             else "Hang watchdog: the minidump failed")
            except Exception as error:
                lines.append(f"Hang watchdog: the minidump failed ({error})")
        report = log_path.parent / f"hang-{stamp}.txt"
        for old in sorted(log_path.parent.glob("hang-*.txt"))[:-9]:  # with the new one, the newest 10 stay
            old.unlink(missing_ok=True)
        report.write_text("\n".join(lines) + "\n", encoding="utf-8")
        reports.append(report)
        print(f"Hang watchdog: the game froze; report {report}", flush=True)


def remove_pipeline_binaries(cache):
    """Deletes the pipeline binaries earlier versions saved (<cache>/<game>*/pipeline-binaries,
    ~2 MB each, 20 GB on a tester's PC) on a background thread while the game runs: they are
    no longer used (24 Oct 2026). A start that ends first leaves the rest to the next start."""
    folders = [path for path in cache.glob("*/pipeline-binaries") if path.is_dir()]
    if not folders:
        return

    def work():
        files = size = 0
        for folder in folders:
            for path in folder.iterdir():
                try:
                    size += path.stat().st_size
                    path.unlink()
                    files += 1
                except OSError:
                    pass
            try:
                folder.rmdir()
            except OSError:
                pass
        print(f"Pipeline binaries: {files} old files removed ({size / 2**30:.1f} GB), no longer used",
              flush=True)

    threading.Thread(target=work, name="remove-pipeline-binaries", daemon=True).start()


def pipeline_binaries_requested(env):
    """GOW3_PIPELINE_BINARIES: the launcher's toggle passes 1 (on) or 0 (off). Read like the
    runtime's EmulatorSettingsImpl::Flag (vk_instance.cpp): unset/empty or not starting with
    1/y/t is off. The 256 KiB per-file and 256 MiB store guards are runtime side."""
    value = env.get("GOW3_PIPELINE_BINARIES")
    return bool(value) and value[0] in ("1", "y", "t")


def configure_pipeline_binaries(env, cache):
    """Applies the bounded pipeline binary store switch before a launch. An inherited =1 (the
    launcher's enabled toggle or a test) is kept and the store is left alone; off (the default,
    or the launcher's =0) removes the old pipeline binary store as before. Returns whether the
    store is in use."""
    env.setdefault("GOW3_PIPELINE_BINARIES", "0")
    enabled = pipeline_binaries_requested(env)
    if not enabled:
        remove_pipeline_binaries(Path(cache))
    return enabled


def instance_suffix():
    """UNCHARTED_INSTANCE=<n> (n >= 2; co-op tests, 25 Oct 2026): another game on this PC with its
    own folders (analysis/<game>-i<n>, analysis/uncharted-user-i<n>), so that two instances can
    play each other over the LAN transport (gow3_pc/src/runtime_net.c). Instance 1, the default,
    uses the normal folders."""
    value = os.environ.get("UNCHARTED_INSTANCE", "1").strip()
    return f"-i{int(value)}" if value.isdigit() and int(value) >= 2 else ""


# What a new instance's user folder starts with (copied once from the main one): settings, saves,
# trophies and the shader caches (an empty cache would compile for minutes).
INSTANCE_USER_SEED = ("probe.ini", "probe-u1.ini", "probe-u2.ini", "probe-u3.ini",
                      "disabled-optimizations.txt", "skip.txt", "savedata", "trophy", "cache", "shader")


def user_dir():
    """The user folder (saves, settings, caches) of this instance."""
    main_user = analysis_dir() / "uncharted-user"
    suffix = instance_suffix()
    if not suffix:
        return main_user
    user = analysis_dir() / f"uncharted-user{suffix}"
    if not user.exists():
        user.mkdir(parents=True)
        for name in INSTANCE_USER_SEED:
            source = main_user / name
            if source.is_dir():
                shutil.copytree(source, user / name)
            elif source.is_file():
                shutil.copy2(source, user / name)
        print(f"Instance {suffix[2:]}: new user folder {user} (settings, saves and caches copied)")
    return user


def ensure_user_defaults(user):
    """Create the player's editable runtime toggle file on first run only."""
    target = Path(user) / "disabled-optimizations.txt"
    if not target.exists():
        try:
            target.write_text("0\n", encoding="ascii")
        except OSError:
            pass


def prepare_trophy_names(game, user):
    """The names/descriptions cache for the trophy packs in the game folder (tools/trophy_names.py,
    from the player's own copy of the game); None when there is no readable pack. Names are
    optional: a damaged or missing pack never keeps the game from starting."""
    try:
        import trophy_names
        return trophy_names.prepare(game, Path(user) / "trophy")
    except Exception as error:
        print(f"Trophy names: {error}")
        return None


def add_trophy_names(env, game, user):
    """Prepares the trophy names cache and points the runtime at it (GOW3_TROPHY_NAMES)."""
    cache = prepare_trophy_names(game, user)
    if cache:
        env["GOW3_TROPHY_NAMES"] = str(cache)
    return cache


def changed_game_files(game, executable):
    """Files of this game in the player's copy whose size is not the original's
    (tools/check_game_files.py's list, sizes only); [] when the list cannot be read."""
    import gzip
    try:
        with gzip.open(ROOT / "tools" / "game_files_102.json.gz", "rt", encoding="utf-8") as f:
            wanted = json.load(f)
    except (OSError, ValueError):
        return []
    folders = (GAME_KEYS[executable] + "data/", "shareddata/")
    changed = []
    for name, size in wanted.items():
        if size >= 0 and name.startswith(folders):
            try:
                if (Path(game) / name).stat().st_size != size:
                    changed.append(name)
            except OSError:
                pass  # missing: an incomplete copy, not a modification
    return changed


def achievement_blocks(executable, game=None, custom_pokes=False):
    """The cheats and modifications of this start: with any, trophies unlock no Recomp Achievements
    (GOW3_ACH_BLOCK, gow3_pc/src/runtime_achievements.c). Display, sound, control and quality options
    are not modifications."""
    reasons = []
    if cheat_names(executable):
        reasons.append("cheats")
    if os.environ.get("UNCHARTED_UNLOCK_REWARDS", "0") == "1":
        reasons.append("unlocked_rewards")  # skins, weapons and tweaks such as One-Shot Kills
    if os.environ.get("UNCHARTED_UNLOCK", "0") == "1":
        reasons.append("unlocked_chapters")
    if os.environ.get("UNCHARTED_DEBUG_MENU", "0") == "1":
        reasons.append("debug_menu")
    if os.environ.get("UNCHARTED_MOD_DIR") or os.environ.get("UNCHARTED_COOP_OVERLAY"):
        reasons.append("mods")
    if custom_pokes:
        reasons.append("memory_edits")
    if game is not None and (changed := changed_game_files(game, executable)):
        print(f"Recomp Achievements: {len(changed)} changed game file(s), the first: {changed[0]}")
        reasons.append("changed_game_files")
    return reasons


def recomplauncher_listening(env=None):
    """RecompLauncher (RL_SESSION) or Test Mode (RL_ACH_TEST other than 0) is there."""
    env = os.environ if env is None else env
    test = env.get("RL_ACH_TEST", "")
    return bool(env.get("RL_SESSION") or (test and test != "0"))


def test_env_key_allowed(key):
    """test-env.txt must not enable tracking or change the Recomp Achievements decision."""
    upper = key.strip().upper()
    return not (upper.startswith("GOW3_ACH_") or upper.startswith("RL_ACH_") or upper == "RL_SESSION")


def export_trophy_xml(user):
    """Write shadPS4-compatible NPWRxxxxx_00.XML progress files from the runtime's trophyNN.txt
    state and the names cache. Best effort: a missing pack never breaks a game exit."""
    try:
        import trophy_names
        files = trophy_names.export_shadps4_xml(user)
        if files:
            print(f"Trophies: exported {len(files)} shadPS4-compatible XML file(s) to {files[0].parent}",
                  flush=True)
        return files
    except Exception as error:
        print(f"Trophies: XML export failed: {error}")
        return []


def net_mode():
    """LAN multiplayer (the launcher's Multiplayer page, Uncharted 2 only, 25 Oct 2026):
    UNCHARTED_NET_MODE=host|join starts Uncharted 2's own online game ("task online") with the
    LAN transport (gow3_pc/src/runtime_net.c) and the stand-ins for the removed session layer
    (runtime_coop.c's netinit). Off unless set."""
    mode = os.environ.get("UNCHARTED_NET_MODE", "").strip().lower()
    return mode if mode in ("host", "join") else ""


def net_lobby():
    """The lobby before each match (runtime_coop_menu.c mpmenu lobby); UNCHARTED_NET_LOBBY=0 = off."""
    return os.environ.get("UNCHARTED_NET_LOBBY", "1").strip() != "0"


def net_game_env(env, user, roots):
    """The runtime settings of a net game; returns the /app0 overlay it needs (tools/net_overlay.py,
    built from the player's own game files; roots = the /app0 folders, topmost first).
      UNCHARTED_NET_ADDRESS  host: [address:]port to listen on (default 0.0.0.0:27000);
                             join: the host's address[:port] (port 27000 unless given)
      UNCHARTED_NET_GAME     host: the net game (*net-games* index; 114 = The Village co-op)
      UNCHARTED_NET_TITLE    host: its title in the LAN search
      UNCHARTED_NET_NAME     the player's name
      UNCHARTED_NET_SKIN     the player's character: an actor of the game (e.g. mp-hero-elena,
                             hero-default); every machine shows this player with it (GOW3_NET_SKIN,
                             runtime_net.c / runtime_coop_mp.c). Ignored when the game lacks it.
    A joiner gets its player id and the net game from the host's welcome: the boot commands wait
    for it (netwait) before setting up the net game (netinit auto). The per-game settings (levels,
    teams, default character) follow from the net game inside the runtime (runtime_coop_mp.c)."""
    from net_overlay import build_overlay, actor_exists
    skin = os.environ.get("UNCHARTED_NET_SKIN", "").strip().lower()
    if skin and not actor_exists(roots, skin):
        print(f"Net game: character {skin} is not in the game files: the default one is used")
        skin = ""
    overlay = build_overlay(roots, user / "net-overlay", [skin] if skin else [])
    if skin:
        env["GOW3_NET_SKIN"] = skin
    boot = user / "net-boot.txt"
    # mpmenu auto (runtime_coop_menu.c): the game's own results pages after a round (25 Oct, run f6)
    # mpmenu lobby (25 Oct): the game's own Custom Game lobby first, the host's Start Game starts
    # every game (no "task online" then); UNCHARTED_NET_LOBBY=0 starts the match at once as before.
    boot.write_text("at 1\nnetwait\nnetinit auto 64\nmpmenu auto\n" + ("mpmenu lobby\n" if net_lobby() else ""),
                    encoding="ascii")
    env["GOW3_COOP_BOOT"] = str(boot)
    # Multiplayer data the Collection does not ship (e.g. the bullets' MP explosion settings,
    # the first shot faulted) falls back to its single-player twin (runtime_coop_mp.c).
    env.setdefault("GOW3_COOP_MP_TWINS", "1")
    address = os.environ.get("UNCHARTED_NET_ADDRESS", "").strip()
    if name := os.environ.get("UNCHARTED_NET_NAME", "").strip():
        env["GOW3_NET_NAME"] = name[:31]
    if net_mode() == "host":
        env["GOW3_NET_HOST"] = address or "0.0.0.0:27000"
        env["GOW3_NET_GAME"] = os.environ.get("UNCHARTED_NET_GAME", "114").strip() or "114"
        env["GOW3_NET_TITLE"] = os.environ.get("UNCHARTED_NET_TITLE", "")[:47]
        print(f"Net game: hosting net game {env['GOW3_NET_GAME']} on {env['GOW3_NET_HOST']}")
    else:
        if address and ":" not in address:
            address += ":27000"
        env["GOW3_NET_JOIN"] = address or "127.0.0.1:27000"
        env["GOW3_NET_ID"] = "auto"
        print(f"Net game: joining {env['GOW3_NET_JOIN']}")
    return overlay


def native_hdr_composite(env, game_key, render_size, hdr_on):
    """HDR at the game's own size (all three games share the tone pass, gow3_pc/hdr): the scene
    HDR and the float HUD chain live on the upscaling path, so the frame takes it at 1:1
    (GOW3_COMPOSITE_NATIVE) with live reduced scene/post proxies for temporal upscalers; the
    HDR shadows and the upscale follow the live Quality preset while HUD/UI stay native.
    The runtime can enable this session live when HDR is switched on in the game (overlay/Image
    tab), so GOW3_HDR_NATIVE_CAPABLE marks a launch that may use it even while HDR is off now.
    UNCHARTED_HDR_NATIVE=0 keeps the native path (anti-aliasing before post processing, SDR scene).
    The launcher cannot see the display: without HDR output (no HDR display) the renderer removes
    the variables listed in GOW3_COMPOSITE_NATIVE_ENV and the session is the native one."""
    if (game_key not in ("u1", "u2", "u3") or "GOW3_RENDER_RES" in env
            or os.environ.get("UNCHARTED_TEMPORAL_AA", "1") == "0"
            or os.environ.get("UNCHARTED_HDR_NATIVE", "1") == "0"):
        return False
    # The native-composite HDR chain can be enabled live from the in-game Image tab, so a launch
    # that starts with HDR off still advertises the session and its composite shaders. These
    # defaults only matter once the runtime activates the session for HDR; SDR stays native.
    env["GOW3_HDR_NATIVE_CAPABLE"] = "1"
    added_ui = [name for name in ("GOW3_UI_COMPOSITE_PS", "GOW3_UI_TONEMAP_PS") if name not in env]
    env.setdefault("GOW3_UI_COMPOSITE_PS", "749bbec9")
    env.setdefault("GOW3_UI_TONEMAP_PS", "484cdbf5")
    if not hdr_on:
        return False
    added = [name for name in ("GOW3_RENDER_RES", "GOW3_OUTPUT_RES") if name not in env]
    added += added_ui
    env["GOW3_RENDER_RES"] = env["GOW3_OUTPUT_RES"] = f"{render_size[0]}x{render_size[1]}"
    env["GOW3_COMPOSITE_NATIVE"] = "1"
    env.setdefault("GOW3_UI_COMPOSITE_PS", "749bbec9")
    env.setdefault("GOW3_UI_TONEMAP_PS", "484cdbf5")
    env["GOW3_COMPOSITE_NATIVE_ENV"] = ",".join(added)
    return True


class PrepareError(Exception):
    """A preparation script rejected the game copy or failed; the message is player-readable."""


def _write_console(stream, text):
    """Write text to a console stream, replacing characters the stream encoding cannot encode.

    A Windows console or pipe may use a legacy code page (cp1250 etc.) that cannot encode
    replacement characters from preparation-script output; never let reporting crash the launch.
    """
    if stream is None:
        return
    try:
        stream.write(text)
        stream.flush()
        return
    except UnicodeEncodeError:
        pass
    except (OSError, ValueError):
        return
    encoding = getattr(stream, "encoding", None) or "utf-8"
    safe = text.encode(encoding, errors="replace").decode(encoding, errors="replace")
    try:
        stream.write(safe)
        stream.flush()
    except (OSError, ValueError):
        pass


def output_dir(args, executable):
    stem = "uncharted" if executable == "eboot.bin" else Path(executable).stem
    return args.analysis_root / stem if args.analysis_root else analysis_dir() / (stem + instance_suffix())


def prepare_scripts(game, executable, out, capture=False):
    """Run the three preparation scripts for one executable.

    Their combined stdout/stderr is captured through a pipe: launchers start probe with
    pythonw.exe (no usable inherited stdio) and prepare.py calls sys.stdout.reconfigure, which
    crashed there with a bare CalledProcessError and no error text (#463). With capture=False
    the combined output is also streamed to stdout as it arrives; `capture=True` stays quiet.
    """
    scripts = ROOT / "gow3_pc/scripts"
    for script in ("prepare.py", "link_modules.py", "content_profile.py"):
        prepare_command = [sys.executable, str(scripts / script), str(game), "--out", str(out)]
        if script != "content_profile.py":
            prepare_command += ["--executable", executable]
        try:
            # The scripts write UTF-8, as it is read here: the title's TM sign broke the pipe's cp1252.
            process = subprocess.Popen(prepare_command, stdout=subprocess.PIPE,
                                       env={**os.environ, "PYTHONIOENCODING": "utf-8:replace"},
                                       stderr=subprocess.STDOUT, text=True, encoding="utf-8",
                                       errors="replace")
        except OSError as error:
            raise PrepareError(f"could not run {script}: {error}") from error
        lines = []
        stream = getattr(process, "stdout", None)
        if stream is not None:
            try:
                for line in stream:
                    lines.append(line)
                    if not capture:
                        _write_console(sys.stdout, line)
            finally:
                stream.close()
        returncode = process.wait()
        output = "".join(lines).strip()
        if returncode != 0:
            details = [line.strip() for line in output.splitlines() if line.strip()]
            detail = "\n".join(details[-8:]) if details else f"exit code {returncode}"
            raise PrepareError(f"{script} failed:\n{detail}")


def apply_vrr_launch_env(env):
    """Export GOW3_VRR_FORCE only for the explicit vrr_override ini toggle (#461).

    Normal VRR availability is EDID detection (both launcher and runtime, without requiring
    Windows' own VRROptimizeEnable setting). vrr=1 alone must not force VRR on an unrecognized
    display; the launcher's Force VRR optimization toggle sets vrr_override=1.
    """
    override = ini_value(Path(env["GOW3_CONFIG"]), "vrr_override", "0")
    if str(override).strip().lower() in ("1", "true", "yes", "on"):
        env["GOW3_VRR_FORCE"] = "1"
    else:
        env.pop("GOW3_VRR_FORCE", None)


def run_game(args, game, executable, guest_args, loadexec, app0=None, overlays=()):
    """game: the folder the prepare scripts read; app0 (default: game) with overlays laid over
    it is what the game sees as /app0."""
    sys.path.insert(0, str(ROOT / "gow3_pc/scripts"))
    try:
        from game_folder import missing_game_data
    finally:
        sys.path.pop(0)
    problem = missing_game_data(app0 or game, executable)
    if problem:
        print(f"ERROR: {problem}")
        raise SystemExit(2)
    out = output_dir(args, executable)
    user = args.user_dir
    user.mkdir(parents=True, exist_ok=True)
    try:
        prepare_scripts(game, executable, out)
    except PrepareError as error:
        message = f"ERROR: could not prepare {executable}:\n{error}\n"
        stream = sys.stderr if sys.stderr is not None else sys.stdout
        _write_console(stream, message)
        # Also put the error in the run log the launcher/crash report reads (boot.log for a
        # normal --boot launch); pythonw may have no usable stdout/stderr at all (#463).
        out.mkdir(parents=True, exist_ok=True)
        log_name = "boot" if args.boot else "check-imports"
        if getattr(args, "cpu_only", False):
            log_name += "-cpu"
        try:
            (out / (log_name + ".log")).write_text(message, encoding="utf-8")
        except OSError:
            pass
        raise SystemExit(2)
    patches = list(PATCHES[executable])
    if executable == "big2-ps4_Shipping.elf" and os.environ.get("UNCHARTED_TORCH_FORWARD", "1") != "0":
        patches.extend(TORCH_FORWARD_PATCHES)
    if os.environ.get("UNCHARTED_AIM_RANGE", "1") != "0":
        patches.extend(AIM_RANGE_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_FRAME_WAIT", "1") != "0":
        patches.extend(FRAME_BEGIN_WAIT_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_UNLOCK", "0") == "1":
        patches.extend(UNLOCK_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_UNLOCK_REWARDS", "0") == "1":
        patches.extend(REWARD_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_DEBUG_MENU", "0") == "1":
        patches.extend(DEBUG_MENU_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_LANGUAGE_UNLOCK", "1") != "0":
        patches.append(LANGUAGE_MASK_PATCH)
    if os.environ.get("UNCHARTED_FOCUS_RESET", "1") != "0":
        patches.extend(FOCUS_NAN_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_VEHICLE_SPEED_RESET", "1") != "0":
        patches.extend(VEHICLE_SPEED_NAN_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_LEG_IK_RESET", "1") != "0":
        patches.extend(LEG_IK_NAN_PATCHES.get(executable, []))
    patches.extend(water_ripple_dt_patches(executable))
    if executable in JOB_PARAMS_GUARD and os.environ.get("UNCHARTED_JOB_PARAMS_GUARD", "1") != "0":
        patches.append(job_params_guard_patch(executable))
    if executable in ("eboot.bin", "big2-ps4_Shipping.elf") and os.environ.get("UNCHARTED_MOVE_POOL", "1") != "0":
        patches.append(MOVE_ACTION_POOL_PATCH)
    if executable == "big2-ps4_Shipping.elf" and os.environ.get("UNCHARTED_CONVOY_SINK", "1") != "0":
        patches.append(CONVOY_SINK_PATCH)
    # Test knob for that guard (never in the launcher): Uncharted 3's creator at 0xf6da01 stores a
    # null descriptor (mov rcx, [rax+0x78] becomes xor ecx, ecx), so every such job gets the null
    # the players' crash had.
    if executable == "big3-ps4_Shipping.elf" and os.environ.get("UNCHARTED_TEST_JOB_PARAMS_NULL") == "1":
        patches.append(("Uncharted 3 TEST: null job descriptor (UNCHARTED_TEST_JOB_PARAMS_NULL)", [
            ("498b4500488b48784989042449894c2408813810", 4, bytes.fromhex("488b4878"),
             bytes.fromhex("31c99090")),
        ]))
    if executable == "big3-ps4_Shipping.elf":
        if os.environ.get("UNCHARTED_LIGHT_ORTHO_GUARD", "1") != "0":
            patches.append(u3_light_ortho_guard_patch())
        if os.environ.get("UNCHARTED_TEST_LIGHT_ORTHO_NAN") == "1":
            patches.extend([U3_TEST_LIGHT_ORTHO_NAN, U3_TEST_LIGHT_ORTHO_GATE])
    if executable == "eboot.bin" and os.environ.get("UNCHARTED_U1_SHADOW_ORTHO_GUARD", "1") != "0":
        patches.append(u1_shadow_ortho_guard_patch())
    if executable == "eboot.bin" and os.environ.get("UNCHARTED_TEST_U1_SHADOW_ORTHO_NAN") == "1":
        patches.append(u1_shadow_ortho_test_patch(
            guarded=os.environ.get("UNCHARTED_U1_SHADOW_ORTHO_GUARD", "1") != "0"))
    if os.environ.get("UNCHARTED_CUE_PRETOUCH", "1") != "0":
        patches.extend(CUE_PRETOUCH_PATCHES.get(executable, []))
    if os.environ.get("UNCHARTED_RUN_GROUP_FIX", "1") != "0":
        patches.append(RUN_GROUP_PATCH)
    for cheat in cheat_names(executable):
        patches.extend(CHEAT_PATCHES.get(executable, {}).get(cheat, []))
    # Ultrawide render sizes (the launcher's aspect ratio): the wider view (HOR_PLUS_PATCHES).
    size = (os.environ.get(f"UNCHARTED_RESOLUTION_{GAME_KEYS[executable].upper()}")
            or os.environ.get("UNCHARTED_RESOLUTION", "")).lower()
    if "x" in size and os.environ.get("UNCHARTED_HOR_PLUS", "1") != "0":
        size_w, size_h = (int(value) for value in size.split("x"))
        if size_w / size_h > 16 / 9 + 0.01:
            patches.extend(hor_plus_patches(executable))
    if executable == "big3-ps4_Shipping.elf" and (bias := u3_exposure_bias()):
        patches.append(u3_exposure_patch(bias))
    if workers := job_worker_count():
        patches.extend(job_worker_patches(executable, workers))
    if job_sleep_enabled(executable):
        patches.extend(JOB_SLEEP_PATCHES)
        # Diagnostics: UNCHARTED_JOB_SLEEP_SPINS=<n> idle spins before a worker sleeps (1000).
        if spins := os.environ.get("UNCHARTED_JOB_SLEEP_SPINS", "").strip():
            patches.append(("idle job workers: spins before sleeping", [
                ("4d8d7001 807f5900 ???? 4981f8e8030000 7c??", 13, bytes.fromhex("e8030000"),
                 int(spins).to_bytes(4, "little")),
            ]))
    apply_patches(out / "boot-linked.bin", patches)
    # Settings per game (the launcher keeps them apart): the started game's own, also when the
    # Collection menu switches games.
    game_key = GAME_KEYS[executable]
    resolution = (os.environ.get(f"UNCHARTED_RESOLUTION_{game_key.upper()}")
                  or os.environ.get("UNCHARTED_RESOLUTION", "")).lower()
    width, height = (int(value) for value in resolution.split("x")) if resolution else (1920, 1080)
    render_size = (1920, 1080)
    if (width, height) != (1920, 1080):
        # (The earlier Uncharted 3 failures above 1080p - "Command context dcb full", a corrupted
        # pointer while loading - came with asynchronous readbacks, which also broke it at 1080p.)
        image = out / "boot-linked.bin"
        data = bytearray(image.read_bytes())
        # Drake's Fortune keeps its render targets in the GPU area (see resolution_patch): above
        # ~1620p it renders at the largest size that fits there, and the output is upscaled.
        move = executable != "eboot.bin"
        candidates = [(width, height)] + [size for size in U1_FALLBACK_SIZES if size[0] * size[1] < width * height]
        if abs(width / height - 16 / 9) > 0.01:
            # Ultrawide: smaller sizes of the same shape (width/16 and height/4 whole: Uncharted 3
            # asserts widths in steps of 16 in its post processing).
            candidates = [(width, height)] + [
                (int(width * scale) // 16 * 16, int(height * scale) // 4 * 4)
                for scale in (0.9, 0.8, 0.75, 2 / 3, 0.6, 0.5)]
        extra_mib = 0
        for candidate in candidates:
            patched = bytearray(data)
            try:
                extra_mib = resolution_patch(patched, *candidate, move=move)
            except ResolutionTooLarge as error:
                print(f"Render resolution {error}")
                continue
            if candidate != (width, height):
                print(f"Drake's Fortune renders at {candidate[0]}x{candidate[1]} instead of {width}x{height}")
            data, render_size = patched, candidate
            break
        image.write_bytes(data)
    else:
        extra_mib = 0
    env = os.environ.copy()
    # The package's VERSION (or the source tree's tools/VERSION) names the exact build in boot.log
    # and crash reports, so a report cannot silently be from an older install.
    for version_file in (ROOT / "VERSION", ROOT / "tools" / "VERSION"):
        try:
            version = version_file.read_text(encoding="ascii").strip()
        except OSError:
            continue
        if version:
            env.setdefault("GOW3_PORT_VERSION", version)
            break
    add_trophy_names(env, game, user)
    # GOW3_ACH_* flags apply only when RecompLauncher (or a tester) is there to hear of trophies.
    listening = recomplauncher_listening(env)
    if listening:
        custom_pokes = "GOW3_POKE" in env
        if reasons := achievement_blocks(executable, game, custom_pokes):
            env["GOW3_ACH_BLOCK"] = "+".join(reasons)
        else:
            env.pop("GOW3_ACH_BLOCK", None)
    else:
        env.pop("GOW3_ACH_BLOCK", None)
    env.pop("GOW3_ACH_POKE_OK", None)
    wanted = cheat_names(executable)
    rewards = os.environ.get("UNCHARTED_UNLOCK_REWARDS", "0") == "1"
    quality = [name for name in ("hires_shadows", "full_res_textures", "no_dof")
               if os.environ.get("UNCHARTED_" + name.upper(), "0") == "1"
               and name in QUALITY_POKES.get(executable, {})]
    if (wanted or rewards or quality) and "GOW3_POKE" not in env:
        if (game_version(game) or "") >= "01.02":
            pokes = [CHEATS[executable][name] for name in wanted if name in CHEATS.get(executable, {})]
            if wanted:
                print(f"Cheats: {', '.join(n for n in wanted if n in CHEATS.get(executable, {}))}")
            if rewards and REWARD_POKES.get(executable):
                pokes += REWARD_POKES[executable]
                print("Unlock all rewards: on")
            for name in quality:
                pokes += QUALITY_POKES[executable][name]
            if quality:
                print(f"Extra quality: {', '.join(quality)}")
            if pokes:
                env["GOW3_POKE"] = ",".join(pokes)
                if listening:
                    env["GOW3_ACH_POKE_OK"] = env["GOW3_POKE"]  # judged by the options themselves, above
        else:
            print("Cheats and unlocked rewards: need update 1.02 (not used)")
    # Texture filtering (launcher -> Advanced -> Texture filtering): sampler.cpp GOW3_ANISOTROPY raises
    # mipmapped colour textures to at least that ratio (~0% FPS measured in Uncharted 2).
    if (aniso := os.environ.get("UNCHARTED_ANISOTROPY", "0")) in ("2", "4", "8", "16"):
        env.setdefault("GOW3_ANISOTROPY", aniso)
        print(f"Texture filtering: {aniso}x")
    # Measurement logging and live trigger files (frame/fault/wait statistics every 5 s, GPU
    # checkpoints, capture/readback/DMA triggers). On unless the launcher turns it off.
    diagnostics = env.get("UNCHARTED_DIAGNOSTICS", "0") == "1"
    msys = Path(env.get("MSYS2_ROOT", "C:/msys64"))
    env["PATH"] = str(msys / "clang64/bin") + os.pathsep + env.get("PATH", "")
    # UNCHARTED_TEST_GPU_USER_DIR: GPU caches in another folder (tests from an empty shader cache).
    env["GOW3_GPU_USER_DIR"] = env.get("UNCHARTED_TEST_GPU_USER_DIR") or str(user)
    settings = user / f"probe-{game_key}.ini"
    if not settings.exists() and (user / "probe.ini").exists():
        shutil.copy2(user / "probe.ini", settings)  # earlier versions shared one file
    # UNCHARTED_CONFIG_FILE: another settings file (tests that must not touch the player's).
    env["GOW3_CONFIG"] = os.environ.get("UNCHARTED_CONFIG_FILE") or str(settings)
    apply_vrr_launch_env(env)
    # Frame rates above 60 need the fast vblank (GOW3_VBLANK_HZ=0); an explicit one is kept.
    # VRR optimization also uses the fast vblank: its fractional cap below the display refresh
    # is paced by the present limiter, not by display-rate vblank ticks.
    if "GOW3_VBLANK_HZ" not in os.environ:
        limit = ini_value(Path(env["GOW3_CONFIG"]), "fps_limit", "60")
        vrr = ini_value(Path(env["GOW3_CONFIG"]), "vrr", "0")
        if vrr == "1" or (limit.isdigit() and (int(limit) == 0 or int(limit) > 60)):
            env["GOW3_VBLANK_HZ"] = "0"
    # Save profiles (launcher Advanced, GitHub #66, 24 Oct 2026): profile N plays as PS4 user N,
    # whose saves are in analysis\uncharted-user\savedata\N (profile 1: the folder of every earlier
    # version). GOW3_USER_ID set outside the launcher (tests) wins.
    profile = os.environ.get(f"UNCHARTED_SAVE_PROFILE_{game_key.upper()}", "1")
    env.setdefault("GOW3_USER_ID", profile if profile.isdigit() and 1 <= int(profile) <= 16 else "1")
    multithreaded = os.environ.get(f"UNCHARTED_MULTITHREADED_{game_key.upper()}")
    # Drake's Fortune: its weapons drew with another draw's look on some frames with multithreaded
    # rendering (flat grey guns, GitHub #23, 18 Oct 2026), so it ran without it until 0.8.4. The
    # draw pipe's later fixes (writes pending until their packet ran, resource-table walks after
    # the copy shaders) cover it: 0 flashes in 3,484 frame grabs (11 a minute on 18 Oct), and 91 ->
    # 118-120 FPS at a jet ski checkpoint, where its GPU command thread was the limit.
    # UNCHARTED_U1_SINGLE_THREAD=1: off for Drake's Fortune again.
    if executable == "eboot.bin" and multithreaded == "1" and \
            os.environ.get("UNCHARTED_U1_SINGLE_THREAD") == "1":
        print("Multithreaded rendering: off for Drake's Fortune (UNCHARTED_U1_SINGLE_THREAD=1)")
        multithreaded = "0"
    # Drake's Deception froze for good with multithreaded rendering (GitHub #51, Steam Deck, 19 Oct
    # 2026: a fence write on the Vulkan recording thread faulted while the GPU command thread
    # waited for that thread), fixed in the runtime the same day. 21 Oct 2026: the launcher's
    # choice counts again: no freeze in 15-20 min soaks (laptop, desktop walking), and in
    # a heavy Cartagena spot on the NVIDIA GPU it is the difference between 53.7 FPS with 11 stalls
    # over 100 ms (off) and 60 FPS with 1 (on), the single GPU command thread being the limit.
    if multithreaded is not None:
        # 1 Nov 2026: an explicit GOW3_DRAW_PIPE / GOW3_VK_RECORD_THREAD (tests: one of the two
        # alone) wins over the launcher's choice.
        env["GOW3_DRAW_PIPE"] = os.environ.get("GOW3_DRAW_PIPE", multithreaded)
        env["GOW3_VK_RECORD_THREAD"] = os.environ.get("GOW3_VK_RECORD_THREAD", multithreaded)
    # 0.8.4: with multithreaded rendering the GPU command thread no longer waits for the draw
    # recording thread before each nested compute buffer (their packets are checked one by one):
    # Uncharted 2 drained ~5,600 times a second there, a quarter of that thread's time.
    # GOW3_SKIP_IB_DRAIN=0: as before.
    if multithreaded == "1":
        env.setdefault("GOW3_SKIP_IB_DRAIN", "1")
    # Keyboard and mouse (launcher Controls tab, per game; explicit GOW3_* values win).
    for launcher_key, runtime_key in (("KEY_MAP", "GOW3_KEY_MAP"), ("MOUSE_MAP", "GOW3_MOUSE_MAP"),
                                      ("MOUSE", "GOW3_MOUSE"), ("MOUSE_SENS", "GOW3_MOUSE_SENS"),
                                      ("MOUSE_INVERT", "GOW3_MOUSE_INVERT"), ("PROMPTS", "GOW3_PROMPTS"),
                                      ("PAD_MAP", "GOW3_PAD_MAP")):
        value = os.environ.get(f"UNCHARTED_{launcher_key}_{game_key.upper()}")
        if value is not None and runtime_key not in os.environ:
            env[runtime_key] = value
    # GPU readbacks are asynchronous. Unprotected (the runtime default, 2) crashed Uncharted 3
    # within a minute in the Cartagena museum (guest reads of 0xffff... pointers, a compute ring
    # with a garbage indirect buffer) and let characters fly or NPCs fall from the sky (U2, U3,
    # 16 Oct, also on an RTX 5060 laptop). Waiting for every readback (0) was correct but cost U2
    # ~20 FPS. Protected (1) since 16 Oct: new GPU data stays read-protected until it lands,
    # recurring results (the same piece read back again, e.g. luminance) stay readable one frame
    # old as on the console, and pages where the CPU reads other data beside GPU bytes are left
    # readable (BufferCache::noisy_pages): U2 and U3 at 60 FPS, U3 crash-free for 6 minutes.
    # GOW3_ASYNC_READBACK in the environment overrides it (0 waits, 1 protected, 2 unprotected).
    if executable in ("big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
        env.setdefault("GOW3_ASYNC_READBACK", "1")
    # Uncharted 2 reads back data its 64-wide copy shader (cs 6a6422a9) writes on the GPU: read
    # back with the submission it arrived a frame late, and NPCs floated in the air while Nate's
    # feet sank into the floor (also in 0.1.1 and other ports). It now comes back at the frame's
    # end-of-pipe fence, which waits for it (16 Oct; precise readbacks fixed it too, at ~50 FPS).
    # 17 Oct: Uncharted 3 too (user: Nate's legs flicker a little, NPCs float a bit; the same
    # engine and copy shader). Two 90 s U3 runs at 1440p: stable, 56-58 FPS.
    # 19 Oct: Drake's Fortune too (GitHub #6: from the second shot on, enemy grenade launchers'
    # grenades exploded right in front of Drake; the shot started from a frame-old copy of what
    # this shader writes). The user, at the first grenade launcher of chapter 4-5: with it every
    # shot flies to its target, 60 FPS as without it. (Protected readbacks alone did not help.)
    if executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
        env.setdefault("GOW3_COPY64_EOP_READBACK", "1")
    if executable in ("big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
        # Its aim depth of field reads the focus distance from a 1x1 render target the GPU writes;
        # never copied back it stayed 0 and everything behind Nate was blurred while aiming. Tiny
        # GPU-written images now come back with the frame's end-of-pipe fence (16 Oct).
        # 19 Oct: Uncharted 3 too (user: the same blur when aiming; its focus value read 0.0 at
        # 1440p, the same reader: global 0x1a5fdd0 + 0x35f8 in 1.02). Drake's Fortune aims sharp
        # without it, so it skips the copy and the wait.
        env.setdefault("GOW3_TINY_IMAGE_READBACK", "1")
    # 24 Oct (GitHub #140, Uncharted 3 washed out in sunny areas): Uncharted 3 draws its bloom into
    # mips 1 and 2 of a 7-level texture; their render targets became images of their own, so the
    # tonemap read a bloom mip that nothing wrote. GOW3_MIP_TARGETS=1 draws them into the texture's
    # mips (image_info.cpp, texture_cache.cpp). Uncharted 1 and 2 share this post-processing (their
    # bloom mips are lost the same way): to be turned on for them after a test there.
    if executable == "big3-ps4_Shipping.elf":
        env.setdefault("GOW3_MIP_TARGETS", "1")
    # 2 Nov 2026 (GitHub #161/#253, Drake's Fortune water flat dark green without reflections):
    # the water reflection passes draw with a depth buffer whose memory a compute shader uses as
    # an RGBA8 image earlier in the frame, and clear it only through its HTILE (a fill shader).
    # The compute image frees the depth image and its HTILE record, so that clear was lost and the
    # reflection's depth test failed on garbage (U1: 98% black; U2/U3: most reflected geometry
    # disappeared or flickered with view angle). GOW3_HTILE_KEEP_CLEARS=1 keeps HTILE clears of
    # freed depth images (texture_cache.cpp) for all three games; GOW3_HTILE_KEEP_CLEARS=0 in
    # test-env.txt turns it off.
    if executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
        env.setdefault("GOW3_HTILE_KEEP_CLEARS", "1")
    # The PS4's system language (launcher -> Advanced -> Language; runtime_services.c): each game's
    # main menu offers it next to English (Square). 1 = English (US).
    language = os.environ.get("UNCHARTED_LANGUAGE", "").strip()
    if language.isdigit():
        env.setdefault("GOW3_LANGUAGE", language)
    # Speakers (launcher -> Advanced): the layout the games mix their sound for (runtime_audio.c);
    # auto = the Windows output device's (stereo, 5.1 or 7.1), or 2, 6, 8.
    speakers = os.environ.get("UNCHARTED_SPEAKERS", "").strip().lower()
    if speakers in ("auto", "2", "6", "8"):
        env.setdefault("GOW3_AUDIO_SPEAKERS", speakers)
    # Temporal anti-aliasing (in-game menu -> Image: TAA, FSR 3.1/FSR 4 Native AA, DLAA) at the
    # render size, as in the reference Uncharted port (docs: analysis/STATUS.md): the camera comes
    # from the motion blur's camera velocity pass (shader f4b18264; all three games share the post
    # processing), and the anti-aliasing runs on the lit scene before the post processing starts
    # (compute aec539f0). UNCHARTED_TEMPORAL_AA=0 switches it off (no camera tracking at all).
    if os.environ.get("UNCHARTED_TEMPORAL_AA", "1") == "0":
        env["GOW3_UPSCALER"] = "none"
    else:
        env.setdefault("GOW3_VELOCITY_PS", "f4b18264")
        env.setdefault("GOW3_UPSCALE_BEFORE_CS", "aec539f0")
        # Full-screen passes that rebuild positions from the jittered scene depth get the jitter
        # too: the sun shadow pass, shared by the three games (its shadows flickered under TAA,
        # FSR and DLAA; Supermedo/uncharted_pc #261).
        # 4 Nov 2026: also Uncharted 1's boat details (b2a42acf) and Uncharted 3's London bar
        # surfaces (1a08df2d), drawn against a secondary scene depth: unjittered they flickered
        # under DLSS, FSR, XeSS and TAA.
        env.setdefault("GOW3_JITTER_PS", "f614041e,b2a42acf,1a08df2d")
        env["GOW3_SCENE_SIZE"] = f"{render_size[0]}x{render_size[1]}"
        # FSR 4's model files (gow3_pc/tools/fetch_fsr4_assets.sh), when installed; DLAA needs
        # gow3_dlss.dll and nvngx_dlss.dll beside Uncharted.exe.
        fsr4 = ROOT / "gow3_pc/fsr4_shaders"
        if fsr4.is_dir():
            env.setdefault("GOW3_FSR4_DIR", str(fsr4))
        # The renderer's own default is FSR 3; here it starts off until it is picked.
        config = Path(env["GOW3_CONFIG"])
        if ini_value(config, "upscaler", None) is None:
            try:
                text = config.read_text(encoding="utf-8", errors="replace") if config.exists() else ""
                if text and not text.endswith("\n"):
                    text += "\n"
                config.write_text(text + "upscaler=off\n", encoding="utf-8")
            except OSError:
                env.setdefault("GOW3_UPSCALER", "off")
    if extra_mib:
        env["GOW3_DMEM_MB"] = str(5056 + extra_mib + 64)
    # The movie player reads its (1080p) movies with the render size: the decoder scales them to it
    # (gpu/shim/videodec2; else movies come out green and tiled above 1080p).
    if render_size != (1920, 1080):
        env["GOW3_MOVIE_SIZE"] = f"{render_size[0]}x{render_size[1]}"
    # HUD layout (hud_layout): the runtime fits each UI draw into the 16:9 area by its extent.
    if hud := hud_layout(executable, width, height):
        env["GOW3_HUD_ASPECT"] = f"{16 / 9:.7f}"
        env["GOW3_HUD_MODE"] = hud
        if hud == "wide" and (wide_area := hud_wide_aspect(executable)):
            env["GOW3_HUD_WIDE_ASPECT"] = wide_area
        tonemap_ps, composite_ps = HUD_LAYOUT_SHADERS[executable]
        env.setdefault("GOW3_HUD_COMPOSITE_PS", composite_ps)
        env.setdefault("GOW3_UI_TONEMAP_PS", tonemap_ps)  # the in-game HUD is drawn over its frame
        env.setdefault("GOW3_HUD_TRACE", "1")  # HUD draw counts and shaders in the log
        if self_scale := HUD_SELF_SCALE_VS.get(executable):
            env.setdefault("GOW3_HUD_SELF_SCALE_VS", self_scale)
        print(f"HUD: {hud} (the UI in the 16:9 area of {width}x{height})")
    # Output resolution above the render resolution (UNCHARTED_OUTPUT_RES[_U1/_U2/_U3]=WxH): the
    # game draws at the render size and its finished frame is upscaled to the output size where
    # it copies the frame back into the display buffer (pixel shader 749bbec9, the same post
    # processing in all three games): by FSR 3.1, FSR 4 or DLSS, else TAA (at the render size) or
    # nothing, then FSR 1 when its setting is on or a bilinear stretch. The HUD and menus are
    # drawn after that at the output size (TemporalUpscaler::OnComposite). Needs the temporal
    # anti-aliasing's camera tracking.
    output = (os.environ.get(f"UNCHARTED_OUTPUT_RES_{game_key.upper()}")
              or os.environ.get("UNCHARTED_OUTPUT_RES", "")).lower()
    message = apply_upscaling_launch_env(env, render_size, output, width, height)
    if message:
        print(message)
    if native_hdr_composite(env, game_key, render_size,
                            ini_value(Path(env["GOW3_CONFIG"]), "hdr", "0") == "1"):
        print(f"HDR: {render_size[0]}x{render_size[1]} through the upscaling path at 1:1 "
              "(scene HDR, if the display offers HDR10)")
    pad_file=user / "probe-pad.txt"
    pad_file.write_text("",encoding="ascii")
    env["GOW3_PAD_FILE"] = str(pad_file)
    # Start with a serialized renderer while investigating Uncharted loading.
    # The base runtime enables these concurrency optimizations for GOW3.
    env.setdefault("GOW3_DRAW_PIPE", "0")
    env.setdefault("GOW3_VK_RECORD_THREAD", "0")
    env.setdefault("GOW3_NATIVE_TSC", "1")
    # Grey-world diagnosis: timestamped opens/reads of level packs and streams (boot.log).
    # env.setdefault("GOW3_FILE_TRACE", ".pak")  # pack read trace (grey-world diagnosis, done)
    # Frame captures on demand: write a pass count (e.g. 600) into this file; captures land in
    # analysis/uncharted-user/captures. Every draw's/dispatch's buffer addresses are listed.
    if diagnostics:
        env.setdefault("GOW3_CAPTURE_TRIGGER", str(user / "capture.trigger"))
        env.setdefault("GOW3_CAPTURE_ALL_BUFFERS", "1")
    # Grey-world diagnosis: GPU-side writes into the lighting record table the ground shader reads.
    # env.setdefault("GOW3_WATCH_RANGE", "1038e00000:1038f00000")  # done: writer was cs 2d215c3b
    # Dark-interior diagnosis: who writes the 256x8 light ramp LUT at 0x1134ab0000 (all zero).
    # (done: the LUT writer is ps 2d7325a4) Temple frame drops: who writes the two windows the CPU
    # keeps writing into after the GPU (each CPU write downloads with a full GPU wait).
    # (done: GDS-to-memory DMA copies and cs 6a6422a9; fixed by lazy writes and async readbacks)
    # if executable == "eboot.bin":
    #     env.setdefault("GOW3_WATCH_RANGE", "1036200000:1036300000,1061e00000:1061f00000")
    # Grey-world fix test: the ground's constants are written on the GPU (copy shader 2d215c3b) and
    # read from guest memory by the CPU-side SRT walker. Relaxed readbacks (1) never sync GPU writes
    # to guest memory unless the CPU later writes that page; Precise (2) reads them back on CPU reads.
    # env.setdefault("GOW3_READBACKS", "2")  # Precise hangs on Continue (18:35): not usable
    # Retest 14 Oct 21:5x after the capture-job and draw-prep deadlock fixes: hair/cobweb shadow
    # casters read light matrices that a GPU copy shader writes in the same submission.
    # Result: no visual change, ~3 FPS slower, no hang on Continue any more. Off.
    # U2 flashlight test (15 Oct): the light sits exactly at the camera (its source, a GPU-written
    # joint transform, may read as zero). The file analysis/uncharted-user/precise-readbacks turns
    # Precise readbacks on for the next start.
    if (user / "precise-readbacks").exists():
        env.setdefault("GOW3_READBACKS", "2")
        print("Readbacks: precise (analysis/uncharted-user/precise-readbacks)")
    # Test settings for the next start without code changes: KEY=VALUE lines (# comments) in
    # analysis/uncharted-user/test-env.txt; they override everything set above.
    test_env = user / "test-env.txt"
    if test_env.exists():
        for line in test_env.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                key, value = line.split("=", 1)
                if not test_env_key_allowed(key):
                    continue  # tracking and the achievement block are not test settings
                env[key.strip()] = value.strip()
                print(f"Test setting: {key.strip()}={value.strip()}")
    # GPU-written constants back to guest memory for the SRT walker: write "auto"/"off" or
    # "<lo> <hi>" (hex range, one-off) into this file. GOW3_SYNC_GPU_CONSTANTS=1 starts it on.
    if diagnostics:
        env.setdefault("GOW3_READBACK_TRIGGER", str(user / "readback.trigger"))
    # Grey-world fix (confirmed 14 October 2026): GPU-written constants back to guest memory each submission.
    env.setdefault("GOW3_SYNC_GPU_CONSTANTS", "1")
    # Sound-effects diagnosis (gunfire/ambience silent, music fine): Ajm instances, failed jobs,
    # RIFF jobs and 5 s decoder totals in boot.log.
    # env.setdefault("GOW3_AUDIO_TRACE", "1")  # sound diagnosis (done: config read-only patch)
    # env.setdefault("GOW3_FILE_TRACE", "sound1/config")  # sound config opens/reads (done)
    # Sound config load diagnosis: open callback entry, path result, Fios open result, loader result.
    # env.setdefault("GOW3_EXEC_WATCH", "515cc9")  # config loader open result (0 = ok, 0x1e = EROFS)
    # Dark-interior diagnosis: CPU writes to the light ramp LUT texels (0x1134ab0000, all zero).
    # (done: 0 hits from startup; nothing writes the LUT on the CPU)
    # if executable == "eboot.bin":
    #     env.setdefault("GOW3_EXEC_WATCH", "w:1134ab0000,w:1134ab0100,w:1134ab4000,w:1134ab8000")
    # Dark interiors (14 Oct): with async shader compilation a draw whose pipeline is still
    # compiling is skipped, and U1's one-time light ramp LUT draw (ps 2d7325a4, 256x8) never ran,
    # so U1 compiled everything synchronously. Since 15 Oct the pipeline cache compiles draws to
    # small targets (<= 256x256, SmallTargetDraw) synchronously in every game, which covers it;
    # synchronous U1 froze for 1-2.4 s per new area on a Ryzen laptop (18 Oct). Back to the
    # async_shaders setting; UNCHARTED_U1_SYNC_SHADERS=1 restores synchronous compilation.
    if executable == "eboot.bin" and os.environ.get("UNCHARTED_U1_SYNC_SHADERS") == "1":
        env.setdefault("GOW3_ASYNC_SHADERS", "0")
    # Frame drops in the temple (45-57 FPS): GPU thread waits in DownloadMemory for CPU read faults
    # on GPU-modified pages. Every 5 s: fault counts/time, hottest guest instructions and windows.
    if diagnostics:
        env.setdefault("GOW3_FAULT_STATS", "1")
    # Frame rate diagnosis: flip rate/frame time spread every 5 s, compile time on the GPU thread,
    # and details of frames over 40 ms.
    if diagnostics:
        env.setdefault("GOW3_FRAME_STATS", "1")
    # DMA sync mode for the tiled lighting shader, switchable live: write "full", "off" or
    # "pointers <KiB>" into this file (the full sync costs ~10 ms/frame in the temple).
    if diagnostics:
        env.setdefault("GOW3_DMA_TRIGGER", str(user / "dma.trigger"))
    # DMA shaders (tiled lighting; MUBUF ADDR64 shadow cascade loads of hair/cobwebs/characters):
    # make 256 KiB windows at the guest addresses in their user data resident and current,
    # instead of uploading every CPU-dirty resident range before each such draw ("full").
    env.setdefault("GOW3_DMA_SYNC", "pointers 256")
    # GPU time per render pass/dispatch, printed every 5 s (frame-rate diagnosis). Uncharted's
    # frames are marked at the display pass after submitting the recorded work.
    # Off for play: it ends every render pass to time it, which costs frame time itself.
    # env.setdefault("GOW3_GPU_PROFILE", "1")
    # Which code waits for the GPU (scheduler waits by caller), reported with the frame stats.
    if diagnostics:
        env.setdefault("GOW3_PERF_DIAG", "1")
    # Uncharted's tiled lighting shader (cs 0x43b8ee5e) reads per-light records with an
    # index computed on the GPU (waterfall loop over v_readfirstlane); the CPU-side SRT walker
    # cannot pre-read those, so they are read from guest memory on the GPU.
    env.setdefault("GOW3_DIRECT_MEMORY_ACCESS", "1")
    # GPU checkpoints (which draw a lost device was on) cost ~2% of the GPU command thread in heavy
    # Uncharted 2 scenes: only on request (UNCHARTED_GPU_CHECKPOINTS=1), no longer with the
    # performance log every player has on (16 Oct).
    if os.environ.get("UNCHARTED_GPU_CHECKPOINTS") == "1":
        env.setdefault("GOW3_GPU_CHECKPOINTS", "1")
    # The game asserts when the GPU finishes a frame more than 2 s late (FrameBegin,
    # m_gfxEopTick); cached pipelines avoid recompiling every shader on each run.
    # Set GOW3_PIPELINE_CACHE=0 when testing shader recompiler changes.
    env.setdefault("GOW3_PIPELINE_CACHE", "1")
    # No pipeline binaries (24 Oct 2026). Each pipeline made from one kept its ~2 MB in memory:
    # Uncharted 2 used 15.5 GB of RAM with them and 7.0 GB without, and loaded its pipelines in
    # 40 s instead of 9.6 s (the graphics driver's own shader cache does the job, faster).
    # GOW3_PIPELINE_BINARIES=1 (launcher toggle or test-env.txt) turns them back on, now with
    # the runtime's size guards; the launcher passes 1 or 0, and an inherited 1 is kept.
    configure_pipeline_binaries(env, Path(env["GOW3_GPU_USER_DIR"]) / "cache")
    env["GOW3_TOGGLE_FILE"] = str(user / "disabled-optimizations.txt")
    env["GOW3_LOADEXEC_FILE"] = str(loadexec)
    if args.capture:
        capture=out / "captures" / str(time.time_ns())
        capture.mkdir(parents=True)
        trigger=capture / "trigger"
        env["GOW3_FRAME_DUMP_TRIGGER"]=str(trigger)
        env["GOW3_DUMP_DIR"]=str(capture)
        trigger.touch()
    else:
        # On-demand image dumps (no trigger file at start, so nothing is dumped until asked):
        # create analysis/uncharted/dumps/trigger, plus guest-images.trigger listing addresses.
        if diagnostics:
            dumps=out / "dumps"
            dumps.mkdir(parents=True, exist_ok=True)
            env.setdefault("GOW3_FRAME_DUMP_TRIGGER", str(dumps / "trigger"))
            env.setdefault("GOW3_DUMP_DIR", str(dumps))
    # Crash-time reports (runtime_crash.c): beside boot.log, never overwriting earlier reports.
    # GOW3_CRASH_REPORT=0 (passed through from the environment) turns the runtime's reporter off.
    crash_dir = Path(env.get("GOW3_CRASH_DIR") or (out / "crashes"))
    env["GOW3_CRASH_DIR"] = str(crash_dir)
    before_crash = set()
    try:
        if crash_dir.is_dir():
            before_crash = {path.name for path in crash_dir.iterdir() if path.is_file()}
    except OSError:
        pass
    window_icon = game_window_icon(game)
    if window_icon:
        env.setdefault("GOW3_WINDOW_ICON", str(window_icon))
    command = [str(args.runtime_executable or game_executable()), str(out / "boot-linked.bin"),
               "--no-game-hooks", "--low-image", "--content-profile", str(out / "content.bin"),
               "--app0", str(app0 or game), "--user", str(user)]
    # gow3 24 Oct 2026, co-op research: UNCHARTED_COOP_OVERLAY=<dir> lays one more folder over
    # /app0, ahead of the others (e.g. a U2 package manifest without the missing co-op skins,
    # analysis/triage-1022/coop-work/make_coop_overlay.py). Off unless set.
    if coop_overlay := os.environ.get("UNCHARTED_COOP_OVERLAY"):
        command += ["--app0-overlay", coop_overlay]
    if executable == "big2-ps4_Shipping.elf" and net_mode():
        command += ["--app0-overlay", str(net_game_env(env, user, [*overlays, app0 or game]))]
    # UNCHARTED_MOD_DIR: folders laid over the game before the update (the first holding a file
    # wins), e.g. the multiplayer menu built by tools/uc2mp_menu.py.
    mods = [m for m in os.environ.get("UNCHARTED_MOD_DIR", "").split(os.pathsep) if m]
    for overlay in [*mods, *overlays]:
        command += ["--app0-overlay", str(overlay)]
    # guest_args is the game's complete argv; argv[0] is the program name.
    command += ["--guest-path", guest_args[0] if guest_args else "/app0/" + executable]
    for value in guest_args[1:]:
        command += ["--guest-arg", value]
    # Diagnostics: UNCHARTED_RENDERDOC=<RenderDoc folder or renderdoccmd.exe> loads RenderDoc's
    # Vulkan layer (its capture library) into the game: F12 captures a frame (RenderDoc's default
    # folder, %TEMP%\RenderDoc). Found through this process's environment only; nothing is
    # registered, and the game's log stays as it is.
    renderdoc = os.environ.get("UNCHARTED_RENDERDOC")
    if renderdoc:
        layer_dir = Path(renderdoc)
        layer_dir = layer_dir if layer_dir.is_dir() else layer_dir.parent
        if (layer_dir / "renderdoc.json").is_file():
            env["VK_ADD_LAYER_PATH"] = str(layer_dir) + (os.pathsep + env["VK_ADD_LAYER_PATH"]
                                                         if env.get("VK_ADD_LAYER_PATH") else "")
            env["VK_INSTANCE_LAYERS"] = "VK_LAYER_RENDERDOC_Capture"
            env["ENABLE_VULKAN_RENDERDOC_CAPTURE"] = "1"
            env["GOW3_PIPELINE_BINARIES"] = "0"
            print(f"RenderDoc: Vulkan layer from {layer_dir}")
    if not args.boot:
        command.append("--check-imports")
    if args.cpu_only:
        command.append("--cpu-only")
    name = "boot" if args.boot else "check-imports"
    if args.cpu_only:
        name += "-cpu"
    result = {"executable": executable, "command": command, "guest_execution_requested": args.boot, "timeout_seconds": args.seconds}
    if args.capture:
        result["capture_directory"]=str(capture)
    start = time.monotonic()
    with (out / (name + ".log")).open("wb") as log:
        process = subprocess.Popen(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
        result["process_id"] = process.pid
        running = {"pid": process.pid, "runtime": str(Path(command[0]).resolve()),
                   "started_unix_ns": time.time_ns(), "active": True}
        (out / (name + ".running.json")).write_text(json.dumps(running, indent=2), encoding="utf-8")
        # Freeze watchdog (needs the Frame stats lines, i.e. diagnostics on). UNCHARTED_HANG_SECONDS
        # sets its wait (30 s), 0 turns it off.
        hang_seconds = int(os.environ.get("UNCHARTED_HANG_SECONDS", "30") or 0)
        hang_reports = []
        if os.name == "nt" and args.boot and hang_seconds > 0 and env.get("GOW3_FRAME_STATS") == "1":
            import threading
            threading.Thread(target=hang_watchdog, daemon=True,
                             args=(process, out / (name + ".log"), out / "dumps", hang_seconds, hang_reports)).start()
        try:
            if args.capture:
                while process.poll() is None:
                    remaining=args.seconds-(time.monotonic()-start) if args.seconds else 3
                    if remaining<=0:
                        raise subprocess.TimeoutExpired(command,args.seconds)
                    try:
                        process.wait(timeout=min(3,remaining))
                    except subprocess.TimeoutExpired:
                        trigger.touch()
                result["exit_code"]=process.returncode
                result["timed_out"]=False
            else:
                # The launcher's Stop button writes UNCHARTED_STOP_FILE (launcher/uncharted_launcher.pyw
                # stop()): end the game, then let run_once's finally remove the temporary view. A hard
                # kill of this wrapper skipped that finally and leaked a game-update-* folder per Stop (#387).
                timed_out, stopped = wait_for_game_exit(process, args.seconds,
                                                        os.environ.get("UNCHARTED_STOP_FILE", ""))
                result["timed_out"] = timed_out
                if stopped:
                    result["stopped_by_launcher"] = True
                result["exit_code"] = process.wait()
        except subprocess.TimeoutExpired:
            process.kill()
            result["exit_code"] = process.wait()
            result["timed_out"] = True
    result["elapsed_seconds"] = round(time.monotonic() - start, 3)
    running.update(active=False, exit_code=result["exit_code"])
    (out / (name + ".running.json")).write_text(json.dumps(running, indent=2), encoding="utf-8")
    if args.boot:
        # Recognise the engine's missing-data assertion (for example ingame-shaders.cpp after
        # /app0/u2data/... not found) so the CLI and launcher report the real cause rather than a
        # generic crash report. The launcher applies the same helper to boot.log after exit.
        try:
            sys.path.insert(0, str(ROOT / "gow3_pc" / "scripts"))
            try:
                from game_folder import missing_data_crash
            finally:
                sys.path.pop(0)
            missing_message = missing_data_crash(
                (out / (name + ".log")).read_text(encoding="utf-8", errors="replace"), executable)
        except (OSError, ImportError):
            missing_message = None
        if missing_message:
            result["missing_game_data"] = missing_message
            print("Missing game data: " + " ".join(missing_message.split()), flush=True)
    # shadPS4-compatible trophy progress for front-ends such as Playnite (#396).
    export_trophy_xml(user)
    # Crash reports/minidumps written by this run (the runtime also prints their paths as
    # "Crash report:"/"Crash dump:" lines; the launcher looks for those and for our summary below).
    crash_reports, crash_dumps = [], []
    crash_error = None
    try:
        import crash_report
        crash_reports, crash_dumps = crash_report.artifacts(crash_dir, before_crash)
        crash_report.prune(crash_dir)
    except Exception as error:  # the report scan must never take the launcher down
        crash_error = str(error)
    if crash_error:
        result["crash_report_error"] = crash_error
    else:
        result["crash_reports"] = [str(path) for path in crash_reports]
        result["crash_dumps"] = [str(path) for path in crash_dumps]
    if crash_reports or crash_dumps:
        try:
            crash_report.append_log(out / (name + ".log"), crash_reports, crash_dumps)
        except OSError as error:
            result["crash_log_error"] = str(error)
        for path in crash_reports:
            print(f"Crash reporter: report {path}", flush=True)
        for path in crash_dumps:
            print(f"Crash reporter: dump {path}", flush=True)
    (out / (name + ".json")).write_text(json.dumps(result, indent=2), encoding="utf-8")
    # The game has ended: the log can take the freeze reports' names (the launcher looks there).
    if args.boot and hang_reports:
        with open(out / (name + ".log"), "ab") as log:
            log.write("".join(f"\nHang watchdog: the game froze; report {report}" for report in hang_reports)
                      .encode("utf-8") + b"\n")
    attempt = out / "attempts" / (name + "-" + str(time.time_ns()))
    attempt.mkdir(parents=True)
    for suffix in (".log", ".json"):
        shutil.copy2(out / (name + suffix), attempt / (name + suffix))
    for report in hang_reports if args.boot else []:
        shutil.copy2(report, attempt / report.name)
    for report in crash_reports:
        try:
            shutil.copy2(report, attempt / report.name)
        except OSError:
            pass
    print(json.dumps(result, indent=2))
    print(f"Log: {out / (name + '.log')}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", type=Path, default=ROOT / "game/CUSA02344/uroot")
    parser.add_argument("--analysis-root", type=Path,
                        help="Separate build/log directory for isolated experiments")
    parser.add_argument("--user-dir", type=Path,
                        help="Separate player-data directory for isolated experiments")
    parser.add_argument("--runtime-executable", type=Path,
                        help="Run this runtime directly without replacing the installed executable")
    parser.add_argument("--boot", action="store_true", help="Execute guest code after preparation")
    parser.add_argument("--executable", choices=EXECUTABLES, default="eboot.bin")
    parser.add_argument("--guest-arg", action="append", default=None,
                        help="The game's argv, program name first (repeatable). A game started directly gets "
                             "the Collection menu's argv: eboot.bin ispartofuccollection")
    parser.add_argument("--collection-menu", action="store_true",
                        help="Start eboot.bin with the Collection's game selection instead of Drake's Fortune")
    parser.add_argument("--cpu-only", action="store_true")
    parser.add_argument("--capture", action="store_true", help="Request a renderer frame dump every three seconds")
    parser.add_argument("--seconds", type=int, default=30, help="External process time limit; 0 disables it")
    parser.add_argument("--prepare", action="store_true",
                        help="Only prepare the games in --game for a launcher, without a window or game "
                             "start; prints 'progress <0-1> <text>' lines and exits 0 when ready")
    args = parser.parse_args()
    if args.runtime_executable:
        args.runtime_executable = args.runtime_executable.resolve()
        if not args.runtime_executable.is_file():
            parser.error("--runtime-executable must name an existing file")
    if args.seconds < 0:
        parser.error("--seconds must be nonnegative")
    if args.analysis_root:
        args.analysis_root = args.analysis_root.resolve()
    if args.prepare:
        for stream in (sys.stdout, sys.stderr):
            if stream and hasattr(stream, "reconfigure"):
                stream.reconfigure(encoding="utf-8", errors="replace")
        return prepare_copy(args)
    for stream in (sys.stdout, sys.stderr):  # a pipe in cp1252 must not stop a start over one character
        if stream and hasattr(stream, "reconfigure"):
            stream.reconfigure(errors="replace")
    user = args.user_dir.resolve() if args.user_dir else user_dir()
    args.user_dir = user
    user.mkdir(parents=True, exist_ok=True)
    # Release archives no longer ship analysis\; create the player's editable runtime toggle file
    # on first run instead, so re-extracting an archive can never overwrite an existing one.
    ensure_user_defaults(user)
    loadexec = user / "loadexec.txt"
    executable = args.executable
    guest_args = args.guest_arg
    if guest_args is None:
        # As the Collection menu starts each game: "ispartofuccollection" makes eboot.bin start
        # Drake's Fortune itself (without it, it shows the Collection's game selection, whose
        # cursor is on the last game played: the U1 card started U2/U3 after one press of Cross).
        if executable == "eboot.bin" and args.collection_menu:
            guest_args = ["/app0/eboot.bin"]
        else:
            guest_args = ["eboot.bin", "ispartofuccollection"]
            if executable == "big2-ps4_Shipping.elf" and net_mode() and not net_lobby():
                guest_args += ["task", "online"]  # Uncharted 2's own online game (net_mode)
    while True:
        loadexec.unlink(missing_ok=True)
        result = run_once(args, executable, guest_args, loadexec)
        if not args.boot or result["timed_out"] or result["exit_code"] != LOADEXEC_EXIT or not loadexec.exists():
            break
        # The Collection switched games (menu -> Uncharted 2/3, or back to the menu).
        lines = loadexec.read_text(encoding="utf-8", errors="replace").splitlines()
        target = Path(lines[0].strip()).name if lines else ""
        if target not in PATCHES:
            print(f"Game asked to start {lines[0] if lines else '(nothing)'}; not part of the Collection")
            break
        # LoadExec's argv is the new program's complete argv (the menu passes "eboot.bin" as argv[0]
        # for Uncharted 2/3; an extra leading argument makes them skip the menu and load nothing).
        executable, guest_args = target, lines[1:] or ["/app0/" + target]
        print(f"Collection: switching to {executable} {' '.join(guest_args)}")
    return 124 if result["timed_out"] else result["exit_code"]


if __name__ == "__main__":
    sys.exit(main())
