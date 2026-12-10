/*
 * sp_verify.c - byte-for-byte correctness check for smartp2p.h
 *
 * For every protocol (eager, write, read, static, adaptive, learn) with the
 * registration cache on and off, sends many sizes in both directions and
 * checks every byte, the reported length, and that nothing past the end of
 * the message was touched. Also checks fresh buffers every iteration
 * (exercises cache invalidation) and a reused buffer whose contents change
 * (exercises cache hits and the reuse rule).
 *
 * Prints one PASS/FAIL line per group and a final RESULT line.
 */
#include "smartp2p.h"

static const size_t sizes[] = {
    0, 1, 7, 64, 1000, 4095, 4096, 4097, 8192, 8193, 16384, 65535, 65536,
    131071, 131072, 131073, 262144, 300001, 1048576, 1048577, 2097152, 4194304
};
#define NSIZES ((int)(sizeof(sizes) / sizeof(sizes[0])))
#define GUARD 64
#define MAXSZ (4194304 + GUARD)

static unsigned char pat(size_t i, unsigned seed) { return (unsigned char)((i * 131u + seed * 7919u + (i >> 9)) & 0xff); }

/* one message from 'from' to the other rank; returns number of bad bytes seen at the receiver */
static long one_message(int from, unsigned char *sbuf, unsigned char *rbuf, size_t n, unsigned seed) {
    long bad = 0;
    size_t i, got = 0;

    if (sp.rank == from) {
        for (i = 0; i < n; i++) sbuf[i] = pat(i, seed);
        sp_send(sbuf, n);
    } else {
        memset(rbuf, 0xEE, n + GUARD);
        sp_recv(rbuf, n + GUARD, &got);
        if (got != n) bad += 1000000;
        for (i = 0; i < n; i++) if (rbuf[i] != pat(i, seed)) bad++;
        for (i = n; i < n + GUARD; i++) if (rbuf[i] != 0xEE) bad++;
    }
    return bad;
}

static long run_group(const char *proto, int cache, int fresh, unsigned base) {
    long bad = 0;
    int s, round, dir;
    unsigned char *sbuf = NULL, *rbuf = NULL;

    sp_set_proto(proto);
    sp_set_cache(cache);
    if (!fresh) {
        sbuf = (unsigned char *)sp_alloc(MAXSZ);
        rbuf = (unsigned char *)sp_alloc(MAXSZ);
    }
    for (s = 0; s < NSIZES; s++) {
        for (round = 0; round < 3; round++) {
            for (dir = 0; dir < 2; dir++) {
                unsigned seed = base + (unsigned)(s * 101 + round * 7 + dir);
                if (fresh) {
                    sbuf = (unsigned char *)sp_alloc(sizes[s] + GUARD);
                    rbuf = (unsigned char *)sp_alloc(sizes[s] + GUARD);
                }
                bad += one_message(dir, sbuf, rbuf, sizes[s], seed);
                if (fresh) {
                    sp_free(sbuf, sizes[s] + GUARD);
                    sp_free(rbuf, sizes[s] + GUARD);
                }
            }
        }
    }
    if (!fresh) {
        sp_free(sbuf, MAXSZ);
        sp_free(rbuf, MAXSZ);
    }
    return bad;
}

int main(int argc, char **argv) {
    static const char *protos[] = { "eager", "write", "read", "static", "adaptive", "learn" };
    long total_bad = 0;
    int groups = 0, p, cache, fresh;

    MPI_Init(&argc, &argv);
    sp_init();

    for (p = 0; p < 6; p++) {
        for (cache = 1; cache >= 0; cache--) {
            for (fresh = 0; fresh <= 1; fresh++) {
                long bad = run_group(protos[p], cache, fresh, (unsigned)(p * 1000 + cache * 100 + fresh * 10));
                long all = 0;
                MPI_Allreduce(&bad, &all, 1, MPI_LONG, MPI_SUM, MPI_COMM_WORLD);
                groups++;
                total_bad += all;
                if (sp.rank == 0) {
                    printf("%-9s cache=%d buffers=%-6s %d sizes x 3 rounds x 2 directions : %s",
                           protos[p], cache, fresh ? "fresh" : "reused", NSIZES, all ? "FAIL" : "PASS");
                    if (all) printf(" (%ld bad bytes)", all);
                    printf("\n");
                    fflush(stdout);
                }
            }
        }
    }

    sp_print_stats("verify");
    MPI_Barrier(MPI_COMM_WORLD);
    if (sp.rank == 0)
        printf("RESULT: %s (%d groups, %ld bad bytes)\n", total_bad ? "FAIL" : "ALL PASS", groups, total_bad);

    sp_finalize();
    MPI_Finalize();
    return total_bad ? 1 : 0;
}
