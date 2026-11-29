// SPDX-License-Identifier: GPL-2.0-or-later
// Layout of gcw::Shared (src/shared.h), as byte offsets.
export const PAD = 0;            // float[32]
export const SW_SEQ = 128, SW_W = 132, SW_H = 136, SW_PTR = 140;
export const CORE_STATE = 148, FPS = 152, VPS = 156, SPEED = 160, HOST_ALIVE = 164, EMU_SECONDS = 168;
export const CMD_PTR = 176, CMD_WORDS = 180, CMD_W = 184, CMD_R = 188, FRAMES_SENT = 192, FRAMES_DONE = 196, GPU_CAPS = 200, LOCKSTEP = 204, SW_ACK = 208, ABORT_WAIT = 212, JIT_BLOCKS = 216, JIT_MODULES = 220, JIT_INLINE = 224, JIT_FALLBACK = 228, JIT_OFF = 232, JIT_CNT = 236, PH_CPU = 252, PH_GPU = 256, DBG_MOD_PTR = 260, DBG_MOD_LEN = 264, DBG_PC_PTR = 268, DBG_RAM_PTR = 272, PAD_SEEN_STICKS = 276, PAD_SEEN_REST = 280, CHAIN_STATS = 284, DUMP_PC = 292;
export const PAD_INPUTS = ['A', 'B', 'X', 'Y', 'Z', 'Start', 'L', 'R', 'DU', 'DD', 'DL', 'DR', 'MU', 'MD', 'ML', 'MR', 'CU', 'CD', 'CL', 'CR', 'LA', 'RA'];
