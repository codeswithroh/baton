/* Cart-pole plant and the balance control law. Pure C, shared by the QNX
 * plant/balance apps and the host simulation tests.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef BATON_SIM_MODEL_H
#define BATON_SIM_MODEL_H

#include <stdint.h>

typedef struct cartpole {
    double x, xd;      /* cart position (m) and velocity (m/s) */
    double th, thd;    /* pole angle from upright (rad) and rate (rad/s) */
} cartpole_t;

#define CP_TRACK_HALF_M   1.2   /* soft end stops */
#define CP_FALLEN_RAD     0.6

/* Advance the plant by dt seconds under force f (N). */
void cartpole_step(cartpole_t *s, double f, double dt);
int  cartpole_fallen(const cartpole_t *s);

/* Control law: integer sensor units in, force in milli-newtons out.
 * LQR gains for M=1 kg cart, m=0.25 kg pole, l=0.5 m, 1 kHz. */
int32_t balance_law(int32_t pos_um, int32_t vel_um_s,
                    int32_t angle_urad, int32_t angvel_urad_s);

#endif
