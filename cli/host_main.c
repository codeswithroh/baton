/*
 * baton on a development host: the commands that need no target.
 *
 *   build/host/baton keygen DIR NAME
 *   build/host/baton sign KEYFILE BINARY...
 *   build/host/baton verify [-k DIR] BINARY...
 *   build/host/baton audit verify FILE
 *   build/host/baton policy check FILE
 *   build/host/baton incidents DIR
 *   build/host/baton replay DIR [--with VERSION]
 *       replay an incident copied off the target (scp -r root@T:/var/baton/
 *       incidents/12 .) with a host build of the driver: the one that was
 *       pushed, or another version (a fix) with --with
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "offline.h"
#include "../lib/flight.h"

/* the driver builds this host binary carries (host builds of the same
 * sources the target runs) */
extern const baton_driver_t imu_driver;
extern const baton_driver_t motor_driver_v1, motor_driver_v2, motor_driver_v3,
                            motor_driver_v4, motor_driver_v6;
static const baton_driver_t *const builds[] = {
    &motor_driver_v1, &motor_driver_v2, &motor_driver_v3, &motor_driver_v4, &motor_driver_v6,
    &imu_driver,
};

static int cmd_replay(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "usage: baton replay DIR [--with VERSION]\n");
        return 4;
    }
    baton_flight_t f;
    baton_flight_meta_t m;
    if (baton_flight_load(argv[0], &f, &m))
        return 4;
    const char *want = argc >= 3 && !strcmp(argv[1], "--with") ? argv[2] : m.new_version;
    baton_flight_free(&f);
    for (size_t i = 0; i < sizeof builds / sizeof builds[0]; i++)
        if (!strcmp(builds[i]->name, m.driver) && !strcmp(builds[i]->version, want))
            return baton_replay_main(builds[i], argv[0]);
    fprintf(stderr, "baton replay: no host build of %s %s here; have:", m.driver, want);
    for (size_t i = 0; i < sizeof builds / sizeof builds[0]; i++)
        if (!strcmp(builds[i]->name, m.driver))
            fprintf(stderr, " %s", builds[i]->version);
    fprintf(stderr, "\n");
    return 4;
}

int main(int argc, char **argv)
{
    int rc = baton_offline(argc, argv);
    if (rc >= 0)
        return rc;
    if (argc >= 2 && !strcmp(argv[1], "replay"))
        return cmd_replay(argc - 2, argv + 2);
    if (argc >= 3 && !strcmp(argv[1], "audit") && !strcmp(argv[2], "verify")) {
        baton_audit_check_t c;
        return baton_audit_verify_file(argc > 3 ? argv[3] : BATON_AUDIT_FILE, &c, 0);
    }
    fprintf(stderr, "usage: baton keygen DIR NAME | sign KEYFILE BINARY... | verify [-k DIR] BINARY...\n"
                    "             | audit verify FILE | policy check FILE | incidents DIR\n"
                    "             | replay DIR [--with VERSION]\n"
                    "(push, ls and log run on the QNX target)\n");
    return 4;
}
