/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KCAL colour control for the DSPP PCC.
 */

#ifndef _SDE_KCAL_H_
#define _SDE_KCAL_H_

#include <linux/types.h>

/* 1.0 in the PCC's Q15 coefficients */
#define SDE_KCAL_ONE	(1 << 15)

/**
 * sde_kcal_get_matrix: Copy the current KCAL colour matrix
 * @m: receives the 3x3 matrix in Q15; output channel i is
 *     sum over j of m[i][j] * input channel j, for R, G and B
 * Returns false when KCAL is off or set to leave colours unchanged.
 */
bool sde_kcal_get_matrix(s32 m[3][3]);

/**
 * sde_kcal_init: Create /sys/devices/platform/kcal_ctrl.0
 */
int sde_kcal_init(void);

/**
 * sde_kcal_exit: Remove /sys/devices/platform/kcal_ctrl.0
 */
void sde_kcal_exit(void);

#endif /* _SDE_KCAL_H_ */
