/*
 * balance: the client application. A 1 kHz control loop that reads
 * /dev/imu0 and commands /dev/motor0, and counts its own missed deadlines.
 * It knows nothing about Baton: it opens both devices once at start and
 * keeps the same file descriptors through every upgrade and rollback.
 *
 * A cycle is "on time" when its motor command has been accepted before the
 * next cycle is due. Every count printed or sent is about this program.
 *
 * If a device's server dies (EBADF, ESRCH, ...), balance reopens it on the
 * next cycle, like any robust client of a resource manager. Baton makes
 * that unnecessary for upgrades; the chaos tests use it to measure what a
 * driver crash outside an upgrade costs.
 *
 * It also writes its counters to /dev/shmem/balance.stat for scripts:
 *   pid cycles late io_errors imu_err motor_err reopens
 *
 * usage: balance [-t HOST:PORT] [-n SECONDS] [-p PRIORITY] [-r HZ]
 *                [-i IMU] [-m MOTOR] [-k ID] [-L LIMIT_MN]
 *   -r  loop rate (default 1000); lower it on slow emulated targets
 *   -i  sensor device (default /dev/imu0)
 *   -m  motor device (default /dev/motor0)
 *   -k  loop id for telemetry and the stat file: id 0 writes balance.stat,
 *       id N writes balanceN.stat (default 0)
 *   -L  set the motor's force limit (mN) with DCMD_MOTOR_SET_LIMIT when the
 *       motor is opened; for a smaller actuator (default: leave it)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <devctl.h>
#include <netinet/in.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/syspage.h>

#include "../../sim/model.h"
#include "../../drivers/imu/imu.h"
#include "../../drivers/motor/motor.h"

static long PERIOD_US = 1000;
static const char *imu_path = "/dev/imu0";
static const char *motor_path = "/dev/motor0";
static int32_t limit_mN;            /* 0: leave the driver's limit alone */

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }

static int server_gone(int err)
{
    return err == EBADF || err == ESRCH || err == ENXIO || err == ESTALE ||
           err == ECONNREFUSED || err == EHOSTDOWN;
}

static int open_motor(void)
{
    int fd = open(motor_path, O_RDWR);
    if (fd < 0)
        return -1;
    int32_t one = 1;
    if ((limit_mN > 0 && devctl(fd, DCMD_MOTOR_SET_LIMIT, &limit_mN, sizeof limit_mN, NULL) != EOK) ||
        devctl(fd, DCMD_MOTOR_ENABLE, &one, sizeof one, NULL) != EOK) {
        close(fd);
        return -1;
    }
    return fd;
}

int main(int argc, char **argv)
{
    int udp = -1, opt, prio = 50, id = 0;
    long seconds = 0;
    struct sockaddr_in to;
    while ((opt = getopt(argc, argv, "t:n:p:r:i:m:k:L:")) != -1) {
        if (opt == 't') {
            char host[64];
            strncpy(host, optarg, sizeof host - 1);
            host[sizeof host - 1] = 0;
            char *c = strchr(host, ':');
            if (!c)
                continue;
            *c = 0;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port = htons((uint16_t)atoi(c + 1));
            if (inet_pton(AF_INET, host, &to.sin_addr) == 1)
                udp = socket(AF_INET, SOCK_DGRAM, 0);
        } else if (opt == 'n') {
            seconds = atol(optarg);
        } else if (opt == 'p') {
            prio = atoi(optarg);
        } else if (opt == 'r' && atoi(optarg) >= 10 && atoi(optarg) <= 10000) {
            PERIOD_US = 1000000L / atoi(optarg);
        } else if (opt == 'i') {
            imu_path = optarg;
        } else if (opt == 'm') {
            motor_path = optarg;
        } else if (opt == 'k' && atoi(optarg) >= 0 && atoi(optarg) <= 9) {
            id = atoi(optarg);
        } else if (opt == 'L' && atoi(optarg) > 0) {
            limit_mN = atoi(optarg);
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int imu = open(imu_path, O_RDONLY);
    int motor = open_motor();
    if (imu < 0 || motor < 0) {
        fprintf(stderr, "balance: open and enable %s, %s: %s\n", imu_path, motor_path, strerror(errno));
        return 1;
    }
    char stat_path[64];
    if (id)
        snprintf(stat_path, sizeof stat_path, "/dev/shmem/balance%d.stat", id);
    else
        strlcpy(stat_path, "/dev/shmem/balance.stat", sizeof stat_path);
    int stat_fd = open(stat_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    uint64_t reopens = 0;

    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, _PULSE_CODE_MINAVAIL, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, PERIOD_US * 1000 }, { 0, PERIOD_US * 1000 } };
    timer_settime(tid, 0, &its, NULL);

    const uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    const uint64_t period = cps * PERIOD_US / 1000000ull;
    uint64_t cycles = 0, misses = 0, io_errors = 0, last_report = 0;
    uint64_t imu_err = 0, motor_err = 0;
    int last_errno = 0;
    uint64_t release = 0;
    int32_t force = 0;

    printf("balance %d: %s -> %s at %ld Hz, priority %d\n", id, imu_path, motor_path,
           1000000L / PERIOD_US, prio);
    fflush(stdout);

    while (!stop) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) < 0)
            continue;
        uint64_t now = ClockCycles();
        release = release ? release + period : now;
        if (now > release + period)     /* we fell a whole period behind */
            release = now;

        if (motor < 0 && (motor = open_motor()) >= 0)
            reopens++;
        if (imu < 0 && (imu = open(imu_path, O_RDONLY)) >= 0)
            reopens++;
        imu_sample_t s;
        if (imu >= 0 && read(imu, &s, sizeof s) == (ssize_t)sizeof s) {
            force = balance_law(s.pos_um, s.vel_um_s, s.angle_urad, s.angvel_urad_s);
            if (motor < 0 || write(motor, &force, sizeof force) != (ssize_t)sizeof force) {
                io_errors++;
                motor_err++;
                last_errno = motor < 0 ? ENOENT : errno;
                if (motor >= 0 && server_gone(errno)) {
                    close(motor);
                    motor = -1;
                }
            }
        } else {
            io_errors++;
            imu_err++;
            last_errno = imu < 0 ? ENOENT : errno;
            if (imu >= 0 && server_gone(errno)) {
                close(imu);
                imu = -1;
            }
        }
        cycles++;
        if (ClockCycles() > release + period)
            misses++;

        if (udp >= 0 && cycles - last_report >= (uint64_t)(20000 / PERIOD_US + 1)) {
            last_report = cycles;
            char line[256];
            int n = snprintf(line, sizeof line,
                             "{\"src\":\"balance\",\"id\":%d,\"cycles\":%llu,\"misses\":%llu,"
                             "\"errors\":%llu,\"imu_err\":%llu,\"motor_err\":%llu,\"errno\":%d,"
                             "\"force_mN\":%d}\n",
                             id, (unsigned long long)cycles, (unsigned long long)misses,
                             (unsigned long long)io_errors, (unsigned long long)imu_err,
                             (unsigned long long)motor_err, last_errno, force);
            sendto(udp, line, (size_t)n, 0, (struct sockaddr *)&to, sizeof to);
        }
        if (stat_fd >= 0 && cycles % 10 == 0) {
            char st[160];
            int n = snprintf(st, sizeof st, "%d %llu %llu %llu %llu %llu %llu\n", getpid(),
                             (unsigned long long)cycles, (unsigned long long)misses,
                             (unsigned long long)io_errors, (unsigned long long)imu_err,
                             (unsigned long long)motor_err, (unsigned long long)reopens);
            pwrite(stat_fd, st, (size_t)n, 0);
            ftruncate(stat_fd, n);
        }
        if (seconds && cycles >= (uint64_t)seconds * (1000000 / PERIOD_US))
            break;
    }

    int32_t zero = 0;
    if (motor >= 0)
        devctl(motor, DCMD_MOTOR_ENABLE, &zero, sizeof zero, NULL);
    printf("balance %d: %llu cycles, %llu late, %llu I/O errors\n",
           id, (unsigned long long)cycles, (unsigned long long)misses, (unsigned long long)io_errors);
    return 0;
}
