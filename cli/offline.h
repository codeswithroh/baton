/* baton commands that run without batond (target or host).
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef BATON_OFFLINE_H
#define BATON_OFFLINE_H

#include "../lib/trust.h"

#define BATON_TRUSTED_DIR  "/etc/baton/trusted"
#define BATON_POLICY_FILE  "/etc/baton/policy.conf"
#define BATON_STATE_DIR    "/var/baton"
#define BATON_AUDIT_FILE   BATON_STATE_DIR "/audit.log"
#define BATON_INCIDENT_DIR BATON_STATE_DIR "/incidents"

/* An incident's directory from "12" (under BATON_INCIDENT_DIR) or a path. */
void baton_incident_path(const char *arg, char *out, size_t cap);
/* The value of "key: value" in DIR/incident.txt. 0 or -1. */
int  baton_incident_field(const char *dir, const char *key, char *out, size_t cap);

/* keygen, sign, verify, policy check, incidents; -1 if argv[1] is none of them */
int baton_offline(int argc, char **argv);

/* 0 intact, 2 broken, 4 unreadable; prints the result unless quiet and intact */
int baton_audit_verify_file(const char *path, baton_audit_check_t *c, int quiet);

#endif
