/*
 * sp_overlap.c - can the sender compute while a large message moves?
 * (reproduces the sender-side overlap experiment of Sur et al.)
 *
 * Rank 0:  t0; isend(msg); compute(W); wait(); recv(4-byte ack); t1
 * Rank 1:  recv(msg); send(ack)          -- always waiting, like the paper
 *
 * First the pure communication time T_pure is measured with W = 0, then the
 * same thing with W = T_pure of busy computation. Overlap follows the OSU
 * micro-benchmark convention:
 *
 *     overlap% = max(0, 100 * (1 - (T_total - W) / T_pure))
 *
 * 100% means the whole transfer hid behind the computation, 0% means the
 * transfer only started after the computation finished.
 *
 * Variants:
 *   eager        copy into bounce buffers during isend, the card sends meanwhile
 *   write        RDMA-Write rendezvous: the CTS waits until the sender returns
 *   write+poll   same, but the compute loop calls sp_poll() every ~5 us
 *                (manual progress, what MPI libraries ask applications to do)
 *   read         RDMA-Read rendezvous: the receiver pulls the data on its own
 */
#include "smartp2p.h"

#define ITERS 40
#define WARM 5

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static volatile double sink;

/* busy "computation" for us microseconds; optionally poke the library every ~5 us */
static void compute(double us, int poll) {
    uint64_t end = sp_now_ns() + (uint64_t)(us * 1000.0), next = 0;
    double x = 1.0;
    while (sp_now_ns() < end) {
        int k;
        for (k = 0; k < 50; k++) x = x * 1.0000001 + 1e-9;
        if (poll && sp_now_ns() >= next) { sp_poll(); next = sp_now_ns() + 5000; }
    }
    sink = x;
}

/* median rank-0 time of one isend/compute/wait/ack exchange */
static double exchange(char *buf, size_t n, double w, int poll) {
    double t[ITERS];
    int i;
    char ack[4];

    MPI_Barrier(MPI_COMM_WORLD);
    for (i = 0; i < ITERS + WARM; i++) {
        if (sp.rank == 0) {
            struct sp_req r;
            uint64_t t0 = sp_now_ns();
            sp_isend(buf, n, &r);
            if (w > 0) compute(w, poll);
            sp_wait(&r);
            sp_recv(ack, sizeof(ack), NULL);
            if (i >= WARM) t[i - WARM] = (sp_now_ns() - t0) / 1000.0;
        } else {
            sp_recv(buf, n, NULL);
            sp_send(ack, sizeof(ack));
        }
    }
    if (sp.rank != 0) return 0;
    qsort(t, ITERS, sizeof(double), cmp_double);
    return t[ITERS / 2];
}

int main(int argc, char **argv) {
    static const size_t sizes[] = { 65536, 262144, 1048576, 4194304 };
    static const char *names[] = { "eager", "write", "write+poll", "read" };
    static const char *protos[] = { "eager", "write", "write", "read" };
    static const int polls[] = { 0, 0, 1, 0 };
    char *buf;
    int v, s;

    MPI_Init(&argc, &argv);
    setenv("SP_PROTO", "write", 1);
    sp_init();
    buf = (char *)sp_alloc(4194304);
    memset(buf, 0x42, 4194304);

    if (sp.rank == 0) {
        printf("# sender-side overlap, median of %d runs, times in microseconds\n", ITERS);
        printf("# %-11s %9s %10s %10s %10s %9s\n", "variant", "size", "T_pure", "compute", "T_total", "overlap%");
    }
    for (s = 0; s < 4; s++) {
        for (v = 0; v < 4; v++) {
            double pure, w, total = 0, ov = 0;
            sp_set_proto(sp.rank == 0 ? protos[v] : "eager");   /* rank 1 only sends tiny acks */
            pure = exchange(buf, sizes[s], 0, 0);
            w = pure;
            MPI_Bcast(&w, 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
            total = exchange(buf, sizes[s], w, polls[v]);
            if (sp.rank == 0) {
                ov = 100.0 * (1.0 - (total - w) / pure);
                if (ov < 0) ov = 0;
                printf("  %-11s %9zu %10.1f %10.1f %10.1f %8.1f%%\n", names[v], sizes[s], pure, w, total, ov);
                fflush(stdout);
            }
        }
    }
    sp_free(buf, 4194304);
    sp_finalize();
    MPI_Finalize();
    return 0;
}
