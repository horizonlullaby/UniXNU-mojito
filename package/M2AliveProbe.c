// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in diagnostic liveness beacon for the Y900 iPadOS bring-up.
//
// With m2-alive-panic=<seconds> on the kernel command line, the arm function
// (called by load_init_program just before the /sbin/launchd load) starts a
// kernel thread that sleeps that long and then panics. The panic screen proves
// that the kernel mounts succeeded and the launchd entry path was reached even
// if the GOP text console produces no visible output yet.
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>

static int m2_alive_seconds = 25;

static void
m2_alive_beacon(void *arg, wait_result_t wr)
{
    (void)arg;
    (void)wr;
    int seconds = m2_alive_seconds;
    IOSleep((unsigned)(seconds * 1000));
    panic("M2 ALIVE: launchd started after %ds", seconds);
}

void
m2_alive_probe_arm(void)
{
    int seconds = 0;
    if (!PE_parse_boot_argn("m2-alive-panic", &seconds, sizeof(seconds)) || seconds <= 0) {
        return;
    }
    m2_alive_seconds = seconds;
    thread_t thread = NULL;
    kern_return_t kr = kernel_thread_start(m2_alive_beacon, NULL, &thread);
    if (kr == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("M2 alive probe armed: %d s\n", seconds);
    }
}
