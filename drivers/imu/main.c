/* SPDX-License-Identifier: Apache-2.0 */
#include "baton/baton.h"

extern const baton_driver_t imu_driver;

int main(int argc, char **argv)
{
    return baton_main(&imu_driver, argc, argv);
}
