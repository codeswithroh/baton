/* baton commands that run without batond (target or host).
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef BATON_OFFLINE_H
#define BATON_OFFLINE_H

#include "../lib/trust.h"

#define BATON_TRUSTED_DIR  "/etc/baton/trusted"
#define BATON_POLICY_FILE  "/etc/baton/policy.conf"
#define BATON_STATE_DIR    "/var/baton"
#define BATON_AUDIT_FILE   BATON_STATE_DIR "/audit.log"

/* keygen, sign, verify, policy check; -1 if argv[1] is none of them */
int baton_offline(int argc, char **argv);

/* 0 intact, 2 broken, 4 unreadable; prints the result unless quiet and intact */
int baton_audit_verify_file(const char *path, baton_audit_check_t *c, int quiet);

#endif
