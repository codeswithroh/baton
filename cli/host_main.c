/*
 * baton on a development host: the commands that need no target.
 *
 *   build/host/baton keygen DIR NAME
 *   build/host/baton sign KEYFILE BINARY...
 *   build/host/baton verify [-k DIR] BINARY...
 *   build/host/baton audit verify FILE
 *   build/host/baton policy check FILE
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "offline.h"

int main(int argc, char **argv)
{
    int rc = baton_offline(argc, argv);
    if (rc >= 0)
        return rc;
    if (argc >= 3 && !strcmp(argv[1], "audit") && !strcmp(argv[2], "verify")) {
        baton_audit_check_t c;
        return baton_audit_verify_file(argc > 3 ? argv[3] : BATON_AUDIT_FILE, &c, 0);
    }
    fprintf(stderr, "usage: baton keygen DIR NAME | sign KEYFILE BINARY... | verify [-k DIR] BINARY...\n"
                    "             | audit verify FILE | policy check FILE\n"
                    "(push, ls and log run on the QNX target)\n");
    return 4;
}
