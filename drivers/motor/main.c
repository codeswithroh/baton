/* SPDX-License-Identifier: Apache-2.0 */
#include "baton/baton.h"

extern const baton_driver_t motor_driver;

int main(int argc, char **argv)
{
    return baton_main(&motor_driver, argc, argv);
}
