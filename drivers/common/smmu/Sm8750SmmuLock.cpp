// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdint.h>
#include "../include/Sm8750MmVotes.h"

extern "C" {
volatile uint32_t sm8750_apps_smmu_owner = 0;
volatile uint32_t sm8750_gcc_vote_owner = 0;
volatile uint32_t piano_wcn_rails_state = 0;
volatile uint32_t piano_wcn_pmu_owner = 0;
volatile uint32_t sm8750_scm_owner = 0;
volatile uint32_t sm8750_mm_votes_owner = 0;
// Video can run before PianoDpu probes. Seed only need[MMCX][DISPLAY].
// The first real sender must still resolve its ARC table and complete
// the transaction. Cold suspend programs the separate SLEEP set.
static_assert(4u * SM8750_MM_MMCX + SM8750_MM_DISPLAY == 6u, "MM vote layout");
volatile uint32_t sm8750_mm_votes[SM8750_MM_WORDS] = {0, 0, 0, 0, 0, 0, MUYU_O81_MMCX_VLVL};
/* sm8750_spmi_words is defined and exported by XNU (osfmk/arm64/machine_routines.c). */
}

