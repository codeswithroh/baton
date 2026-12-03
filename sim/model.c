/* SPDX-License-Identifier: Apache-2.0 */
#include <math.h>
#include "model.h"

static const double M = 1.0, m = 0.25, l = 0.5, g = 9.81;
static const double cart_friction = 0.5, pole_friction = 0.002;

static void deriv(const cartpole_t *s, double f, cartpole_t *d)
{
    double st = sin(s->th), ct = cos(s->th), mt = M + m;
    double tmp = (f - cart_friction * s->xd + m * l * s->thd * s->thd * st) / mt;
    double thdd = (g * st - ct * tmp - pole_friction * s->thd / (m * l)) /
                  (l * (4.0 / 3.0 - m * ct * ct / mt));
    d->x = s->xd;
    d->xd = tmp - m * l * thdd * ct / mt;
    d->th = s->thd;
    d->thd = thdd;
}

void cartpole_step(cartpole_t *s, double f, double dt)
{
    cartpole_t k1, k2, k3, k4, t;
    deriv(s, f, &k1);
    t = (cartpole_t){ s->x + k1.x * dt / 2, s->xd + k1.xd * dt / 2, s->th + k1.th * dt / 2, s->thd + k1.thd * dt / 2 };
    deriv(&t, f, &k2);
    t = (cartpole_t){ s->x + k2.x * dt / 2, s->xd + k2.xd * dt / 2, s->th + k2.th * dt / 2, s->thd + k2.thd * dt / 2 };
    deriv(&t, f, &k3);
    t = (cartpole_t){ s->x + k3.x * dt, s->xd + k3.xd * dt, s->th + k3.th * dt, s->thd + k3.thd * dt };
    deriv(&t, f, &k4);
    s->x   += dt / 6 * (k1.x + 2 * k2.x + 2 * k3.x + k4.x);
    s->xd  += dt / 6 * (k1.xd + 2 * k2.xd + 2 * k3.xd + k4.xd);
    s->th  += dt / 6 * (k1.th + 2 * k2.th + 2 * k3.th + k4.th);
    s->thd += dt / 6 * (k1.thd + 2 * k2.thd + 2 * k3.thd + k4.thd);

    /* soft end stops */
    if (s->x > CP_TRACK_HALF_M) { s->x = CP_TRACK_HALF_M; if (s->xd > 0) s->xd = 0; }
    if (s->x < -CP_TRACK_HALF_M) { s->x = -CP_TRACK_HALF_M; if (s->xd < 0) s->xd = 0; }
    /* a fallen pole lies on the cart */
    if (s->th > 1.5) { s->th = 1.5; s->thd = 0; }
    if (s->th < -1.5) { s->th = -1.5; s->thd = 0; }
}

int cartpole_fallen(const cartpole_t *s)
{
    return fabs(s->th) > CP_FALLEN_RAD;
}

int32_t balance_law(int32_t pos_um, int32_t vel_um_s,
                    int32_t angle_urad, int32_t angvel_urad_s)
{
    /* F = -K s, K from a discrete LQR (Q = diag(10,1,100,1), R = 0.01). */
    const double k[4] = { -31.1873, -35.0455, -189.9571, -42.9084 };
    double f = -(k[0] * pos_um * 1e-6 + k[1] * vel_um_s * 1e-6 +
                 k[2] * angle_urad * 1e-6 + k[3] * angvel_urad_s * 1e-6);
    double mN = f * 1000.0;
    if (mN > 2e9) mN = 2e9;
    if (mN < -2e9) mN = -2e9;
    return (int32_t)lrint(mN);
}
