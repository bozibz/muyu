// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <AsmMacroLib.h>

ASM_FUNC(DarwinCurrentEl)
  mrs x0, CurrentEL
  ret

// x0=PA, x1=size: clean and invalidate the data cache lines of a mapped range.
ASM_FUNC(DarwinFlush)
  cbz x1, 2f
  add x1, x0, x1
  mrs x2, ctr_el0
  ubfx x2, x2, #16, #4
  mov x3, #4
  lsl x2, x3, x2
  sub x3, x2, #1
  bic x0, x0, x3
1:
  dc civac, x0
  add x0, x0, x2
  cmp x0, x1
  b.lo 1b
  dsb sy
2:
  ret

// x0=boot_args PA, x1=entry PA, x2=owned PA, x3=owned size, x4=frame buffer
// PA (unused), x5=its size in bytes (unused). EL1 only.
ASM_FUNC(DarwinEnter)
  msr daifset, #15
  add x5, x2, x3
  mrs x6, ctr_el0
  ubfx x6, x6, #16, #4
  mov x7, #4
  lsl x6, x7, x6
  sub x7, x6, #1
  bic x12, x2, x7
  mov x13, x5
  // Clean and invalidate the owned range while MMU, D-Cache, and I-Cache stay
  // enabled so the loop fetches from I-Cache; no memory accesses follow.
1:
  dc civac, x12
  add x12, x12, x6
  cmp x12, x13
  b.lo 1b
  dsb sy
  mrs x4, sctlr_el1
  bic x4, x4, #1
  bic x4, x4, #4
  bic x4, x4, #0x1000
  msr sctlr_el1, x4
  isb
  ic iallu
  tlbi vmalle1
  dsb sy
  isb
  br x1
