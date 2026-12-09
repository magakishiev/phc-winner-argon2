/*
 * Argon2 reference source code package - reference C implementations
 *
 * Copyright 2015
 * Daniel Dinu, Dmitry Khovratovich, Jean-Philippe Aumasson, and Samuel Neves
 *
 * You may use this work under the terms of a Creative Commons CC0 1.0
 * License/Waiver or the Apache Public License 2.0, at your option. The terms of
 * these licenses can be found at:
 *
 * - CC0 1.0 Universal : https://creativecommons.org/publicdomain/zero/1.0
 * - Apache 2.0        : https://www.apache.org/licenses/LICENSE-2.0
 *
 * You should have received a copy of both of these licenses along with this
 * software. If not, they may be obtained at the above URLs.
 *
 * ---------------------------------------------------------------------------
 * Allocation-cleanup test for the experimental persistent-workers failure
 * path.
 *
 * Runs many Argon2id hashes that are forced to fail with ARGON2_THREAD_FAIL
 * (via ARGON2_PW_FAIL_CREATE_AT, read by the -DARGON2_EXPERIMENT_TEST_HOOKS
 * instrumentation) and checks that the peak RSS stays bounded: each failed
 * hash allocates a 64 MiB instance block, so if the experimental failure path
 * did not securely clear and release it, ru_maxrss would grow by ~64 MiB per
 * iteration. On Linux/glibc large allocations are served by mmap and returned
 * to the kernel on free(), so the threshold cleanly separates the leak case
 * from the fixed case.
 *
 * Run as:  ARGON2_PW_FAIL_CREATE_AT=1 experiments/fail_cleanup_test
 * ---------------------------------------------------------------------------
 */

#include <stdio.h>
#include <string.h>
#include <sys/resource.h>

#include "argon2.h"

#define ITERATIONS 20
/* Threshold in kB (256 MiB). One 64 MiB working set + harness stays far below;
 * 20 leaked 64 MiB blocks (1.25 GiB) far exceeds it. The RSS bound is only
 * meaningful for the plain build: ASan keeps freed blocks in its quarantine,
 * so the sanitized build instead relies on ASan itself to flag any
 * use-after-free or double-free of the released instance memory. */
#define MAX_RSS_KB 262144

#ifdef ARGON2_EXP_NO_RSS_CHECK
#define HAVE_RSS_CHECK 0
#else
#define HAVE_RSS_CHECK 1
#endif

int main(void) {
    uint8_t pwd[32], salt[16], out[32];
    long max_rss = -1;
    int i, rc_total = 0;

    for (i = 0; i < 32; ++i) {
        pwd[i] = (uint8_t)i;
    }
    for (i = 0; i < 16; ++i) {
        salt[i] = (uint8_t)(i + 7);
    }

    for (i = 0; i < ITERATIONS; ++i) {
        argon2_context ctx;
        int rc;
        struct rusage ru;

        memset(&ctx, 0, sizeof(ctx));
        ctx.out = out;
        ctx.outlen = sizeof(out);
        ctx.pwd = pwd;
        ctx.pwdlen = sizeof(pwd);
        ctx.salt = salt;
        ctx.saltlen = sizeof(salt);
        ctx.secret = NULL;
        ctx.secretlen = 0;
        ctx.ad = NULL;
        ctx.adlen = 0;
        ctx.t_cost = 3;
        ctx.m_cost = 65536;
        ctx.lanes = 4;
        ctx.threads = 4;
        ctx.version = ARGON2_VERSION_13;
        ctx.allocate_cbk = NULL;
        ctx.free_cbk = NULL;
        ctx.flags = ARGON2_DEFAULT_FLAGS;

        rc = argon2_ctx(&ctx, Argon2_id);
        if (rc != ARGON2_THREAD_FAIL) {
            fprintf(stderr, "iteration %d: expected ARGON2_THREAD_FAIL, got "
                    "%d\n", i, rc);
            rc_total = 1;
        }
        if (getrusage(RUSAGE_SELF, &ru) == 0 &&
            (long)ru.ru_maxrss > max_rss) {
            max_rss = (long)ru.ru_maxrss;
        }
    }

#if HAVE_RSS_CHECK
    printf("fail_cleanup_test: %d failing hashes, peak RSS = %ld kB "
           "(threshold %d kB)\n", ITERATIONS, max_rss, MAX_RSS_KB);
    if (max_rss < 0 || max_rss > MAX_RSS_KB) {
        fprintf(stderr, "FAIL: Argon2 memory was not released after a "
                "recoverable failure (peak RSS %ld kB)\n", max_rss);
        rc_total = 1;
    } else {
        printf("PASS: memory released after recoverable failures\n");
    }
#else
    printf("fail_cleanup_test: %d failing hashes (sanitized build: ASan "
           "checks for use-after-free / double-free; RSS bound disabled)\n",
           ITERATIONS);
#endif
    return rc_total;
}
