/* devctl command encoding. On QNX this is <devctl.h>; on the host we mirror
 * the same bit layout so driver code and tests build unchanged.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef BATON_DCMD_H
#define BATON_DCMD_H

#if defined(__QNX__)
#include <devctl.h>
#else
#define _POSIX_DEVDIR_NONE   0
#define _POSIX_DEVDIR_TO     0x80000000u
#define _POSIX_DEVDIR_FROM   0x40000000u
#define _POSIX_DEVDIR_TOFROM (_POSIX_DEVDIR_TO | _POSIX_DEVDIR_FROM)
#define __DIOF(c, cmd, data)  ((unsigned)(sizeof(data) << 16) + ((c) << 8) + (cmd) + _POSIX_DEVDIR_FROM)
#define __DIOT(c, cmd, data)  ((unsigned)(sizeof(data) << 16) + ((c) << 8) + (cmd) + _POSIX_DEVDIR_TO)
#define __DIOTF(c, cmd, data) ((unsigned)(sizeof(data) << 16) + ((c) << 8) + (cmd) + _POSIX_DEVDIR_TOFROM)
#define __DION(c, cmd)        ((unsigned)((c) << 8) + (cmd) + _POSIX_DEVDIR_NONE)
#define _DCMD_MISC 0x05
#endif

/* Size of the data block encoded in a dcmd. */
#define BATON_DCMD_SIZE(dcmd) ((((unsigned)(dcmd)) >> 16) & 0x3fffu)

/* libbaton's own command, handled before the driver sees anything:
 * bind this connection to a per-open record handed over by a peer build. */
#include <stdint.h>
#define DCMD_BATON_ADOPT __DIOT(_DCMD_MISC, 0xB0, uint64_t)

#endif
