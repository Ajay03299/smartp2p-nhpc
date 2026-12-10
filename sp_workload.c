/*
 * sp_workload.c - are the two switches (adaptive, learn) as good as the best fixed threshold?
 *
 * Eight workloads, each run under ten policies:
 *   eager, rndv (always rendezvous), static at 8K/16K/64K/256K/1M, adaptive
 *   (table + rules), learn (learning switch, no table, no rules), and Intel MPI
 *   (plain MPI_Send/MPI_Recv) as an outside reference
 * Policies are interleaved inside every repetition so cluster noise hits all
 * of them alike, and every policy starts with an empty registration cache.
 *
 *   W1 reuse-512K  100 ping-pongs of 512 KB from the same buffer
 *   W2 fresh-512K  100 ping-pongs of 512 KB, a never-used buffer every time
 *   W3 mixed       300 ping-pongs, sizes 4 KB..4 MB (log-uniform), 70% of
 *                  them from 4 reused buffers, 30% from fresh buffers
 *   W4 reuse-64K   300 ping-pongs of 64 KB from the same buffer
 *   W5 stream-128K 20 x (32 back-to-back 128 KB sends, then one ack)
 *   W6 slow-recv   receiver computes 100 us before each receive; 30 x 128 KB;
 *                  metric is the time the SENDER spends blocked in sp_send
 *   W7 stream-1M   10 x (16 back-to-back 1 MB sends, then one ack)
 *   W8 busy-recv   50 x (256 KB request, receiver computes 200 us first, then
 *                  receives it and answers with a 4-byte ack). The sender never
 *                  sends twice in a row, so only the "receiver is behind" rule
 *                  can help here.
 * Every workload starts with an empty cache and no learned state.
 *
 * Fresh buffers are allocated and touched before the clock starts.
 * Output: median over repetitions per (workload, policy), and each policy's
 * time divided by the best FIXED smartp2p policy for that workload ("oracle";
 * adaptive, learn and Intel MPI are compared against it, not part of it).
 *
 * With SP_WL_EXTRA=1 it also prints
 *   - a decision trace of every workload under adaptive and under learn
 *     (lines "T <policy>:<Wn> ...", see sp_trace_dump in smartp2p.h)
 *   - a learning curve: W3 run 5 times in a row without forgetting anything,
 *     under adaptive and under learn (lines "CURVE <policy> ms ms ms ms ms")
 */
#include "smartp2p.h"

#define NPOL 10
#define NFIXED 7          /* policies 0..6 are fixed: the oracle picks among them */
#define P_ADAPT 7
#define P_LEARN 8
#define P_MPI 9
#define NWL 8
#define REPS 5
#define NPASS 5           /* learning curve: passes over W3 without forgetting */
#define CREPS 3           /* learning curve: repetitions */

static const char *pol_name[NPOL] = { "eager", "rndv", "st-8K", "st-16K", "st-64K", "st-256K", "st-1M", "adaptive",
                                      "learn", "IntelMPI" };
static const size_t pol_thr[NPOL] = { 0, 0, 8192, 16384, 65536, 262144, 1048576, 0, 0, 0 };
static const char *wl_name[NWL] = { "W1 reuse-512K", "W2 fresh-512K", "W3 mixed", "W4 reuse-64K", "W5 stream-128K",
                                    "W6 slow-recv*", "W7 stream-1M", "W8 busy-recv" };

struct msg { size_t len; int fresh, idx; };
static struct msg w1[100], w2[100], w3[300], w4[300];

static char *reuse_buf[4];
static uint64_t lcg_state;

static double urand(void) {
    lcg_state = lcg_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (double)(lcg_state >> 11) / 9007199254740992.0;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int use_mpi;      /* current policy is plain Intel MPI */

static void xs(void *b, size_t n) {
    if (use_mpi) MPI_Send(b, (int)n, MPI_BYTE, 1 - sp.rank, 3, MPI_COMM_WORLD);
    else sp_send(b, n);
}

static void xr(void *b, size_t n) {
    if (use_mpi) MPI_Recv(b, (int)n, MPI_BYTE, 1 - sp.rank, 3, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
    else sp_recv(b, n, NULL);
}

static void apply_policy(int k) {
    use_mpi = (k == P_MPI);
    if (k == 0) sp_set_proto("eager");
    else if (k == 1) sp_set_proto(sp.rndv == SP_P_READ ? "read" : "write");
    else if (k == P_ADAPT || k == P_MPI) sp_set_proto("adaptive");
    else if (k == P_LEARN) sp_set_proto("learn");
    else { sp_set_proto("static"); sp_set_thresh(pol_thr[k]); }
    sp_reset_learning();                            /* start every policy cold */
}

static void busy_us(double us) {
    uint64_t end = sp_now_ns() + (uint64_t)(us * 1000.0);
    while (sp_now_ns() < end) { }
}

/* ping-pong over a message list; returns rank-0 wall time in us */
static double pingpong(const struct msg *m, int n) {
    char **fresh = (char **)calloc((size_t)n, sizeof(char *));
    uint64_t t0;
    double us;
    int i;

    for (i = 0; i < n; i++) {
        if (!m[i].fresh) continue;
        fresh[i] = (char *)sp_alloc(m[i].len);
        memset(fresh[i], 0x11, m[i].len);
    }
    MPI_Barrier(MPI_COMM_WORLD);
    t0 = sp_now_ns();
    for (i = 0; i < n; i++) {
        char *b = m[i].fresh ? fresh[i] : reuse_buf[m[i].idx];
        if (sp.rank == 0) { xs(b, m[i].len); xr(b, m[i].len); }
        else { xr(b, m[i].len); xs(b, m[i].len); }
    }
    us = (sp_now_ns() - t0) / 1000.0;
    for (i = 0; i < n; i++) if (fresh[i]) sp_free(fresh[i], m[i].len);
    free(fresh);
    return us;
}

static double stream(size_t len, int count, int reps) {
    char ack[4];
    uint64_t t0;
    int r, i;
    MPI_Barrier(MPI_COMM_WORLD);
    t0 = sp_now_ns();
    for (r = 0; r < reps; r++) {
        if (sp.rank == 0) {
            for (i = 0; i < count; i++) xs(reuse_buf[0], len);
            xr(ack, sizeof(ack));
        } else {
            for (i = 0; i < count; i++) xr(reuse_buf[0], len);
            xs(ack, sizeof(ack));
        }
    }
    return (sp_now_ns() - t0) / 1000.0;
}

static double slow_receiver(void) {
    char ack[4];
    uint64_t busy = 0;
    int i;
    MPI_Barrier(MPI_COMM_WORLD);
    for (i = 0; i < 30; i++) {
        if (sp.rank == 0) {
            uint64_t t = sp_now_ns();
            xs(reuse_buf[0], 131072);
            busy += sp_now_ns() - t;
        } else {
            busy_us(100.0);
            xr(reuse_buf[0], 131072);
        }
    }
    if (sp.rank == 0) xr(ack, sizeof(ack));
    else xs(ack, sizeof(ack));
    return busy / 1000.0;
}

/* request/answer where the receiver is busy when the request arrives */
static double busy_receiver(void) {
    char ack[4];
    uint64_t t0;
    int i;
    MPI_Barrier(MPI_COMM_WORLD);
    t0 = sp_now_ns();
    for (i = 0; i < 50; i++) {
        if (sp.rank == 0) { xs(reuse_buf[0], 262144); xr(ack, sizeof(ack)); }
        else { busy_us(200.0); xr(reuse_buf[0], 262144); xs(ack, sizeof(ack)); }
    }
    return (sp_now_ns() - t0) / 1000.0;
}

static double run_wl(int w) {
    switch (w) {
    case 0: return pingpong(w1, 100);
    case 1: return pingpong(w2, 100);
    case 2: return pingpong(w3, 300);
    case 3: return pingpong(w4, 300);
    case 4: return stream(131072, 32, 20);
    case 5: return slow_receiver();
    case 6: return stream(1048576, 16, 10);
    default: return busy_receiver();
    }
}

int main(int argc, char **argv) {
    static double res[NWL][NPOL][REPS];
    static double curve[NPOL][NPASS][CREPS];
    const char *ex = getenv("SP_WL_EXTRA");
    int extra = ex && atoi(ex) != 0;
    int i, k, w, r, q;

    MPI_Init(&argc, &argv);
    setenv("SP_PROTO", "adaptive", 1);              /* calibrate the switch points once */
    sp_init();

    for (i = 0; i < 4; i++) { reuse_buf[i] = (char *)sp_alloc(4194304); memset(reuse_buf[i], 0x22, 4194304); }

    for (i = 0; i < 100; i++) { w1[i].len = 524288; w1[i].fresh = 0; w1[i].idx = 0; }
    for (i = 0; i < 100; i++) { w2[i].len = 524288; w2[i].fresh = 1; w2[i].idx = 0; }
    lcg_state = 12345;                              /* same sequence on both ranks */
    for (i = 0; i < 300; i++) {
        int e = (int)(urand() * 10.0);              /* 4 KB .. 4 MB, roughly log-uniform */
        size_t base = (size_t)4096 << e;
        w3[i].len = base + (size_t)(urand() * (double)base);
        if (w3[i].len > 4194304) w3[i].len = 4194304;
        w3[i].fresh = urand() < 0.3;
        w3[i].idx = i % 4;
    }
    for (i = 0; i < 300; i++) { w4[i].len = 65536; w4[i].fresh = 0; w4[i].idx = 0; }

    for (r = 0; r < REPS; r++) {
        for (k = 0; k < NPOL; k++) {
            int kk = (k + r) % NPOL;                /* rotate the order every repetition */
            apply_policy(kk);
            for (w = 0; w < NWL; w++) {
                res[w][kk][r] = run_wl(w);
                sp_reset_learning();                /* every workload starts cold */
            }
            if ((kk == P_ADAPT || kk == P_LEARN) && r == REPS - 1 && sp.rank == 0)
                sp_print_stats(kk == P_ADAPT ? "adaptive, last repetition" : "learn, last repetition");
            sp_reset_stats();
        }
    }

    if (extra) {
        /* why did each message get its protocol? one cold pass of every workload */
        int pk[2] = { P_ADAPT, P_LEARN };
        for (q = 0; q < 2; q++) {
            for (w = 0; w < NWL; w++) {
                char tag[48];
                apply_policy(pk[q]);
                sp_trace_start(4096);
                run_wl(w);
                snprintf(tag, sizeof(tag), "%s:%.2s", pol_name[pk[q]], wl_name[w]);
                if (sp.rank == 0) sp_trace_dump(tag);
                sp_trace_stop();
                sp_reset_learning();
            }
        }
        /* does it get better with experience? W3 several times in a row, nothing forgotten.
           The fixed policies run the same passes, because later passes are warm for
           them too (reused buffers stay registered): the fair yardstick per pass. */
        for (r = 0; r < CREPS; r++) {
            for (q = 0; q < NFIXED + 2; q++) {
                int qq = (q + r) % (NFIXED + 2);    /* 0..6 fixed, 7 adaptive, 8 learn */
                apply_policy(qq);
                for (i = 0; i < NPASS; i++) curve[qq][i][r] = pingpong(w3, 300);
                sp_reset_learning();
            }
        }
    }

    if (sp.rank == 0) {
        double med[NWL][NPOL], best[NWL];
        int bk[NWL];
        for (w = 0; w < NWL; w++) {
            best[w] = 1e300;
            bk[w] = 0;
            for (k = 0; k < NPOL; k++) {
                qsort(res[w][k], REPS, sizeof(double), cmp_double);
                med[w][k] = res[w][k][REPS / 2];
                if (k < NFIXED && med[w][k] < best[w]) { best[w] = med[w][k]; bk[w] = k; }
            }
        }
        printf("# median of %d repetitions, milliseconds (W6: time the sender spent blocked)\n", REPS);
        printf("%-14s", "workload");
        for (k = 0; k < NPOL; k++) printf(" %9s", pol_name[k]);
        printf(" %9s %12s %10s %10s\n", "oracle", "adaptive/or", "learn/or", "mpi/or");
        for (w = 0; w < NWL; w++) {
            printf("%-14s", wl_name[w]);
            for (k = 0; k < NPOL; k++) printf(" %9.3f", med[w][k] / 1000.0);
            printf(" %9s %11.3fx %9.3fx %9.3fx\n", pol_name[bk[w]], med[w][P_ADAPT] / best[w], med[w][P_LEARN] / best[w],
                   med[w][P_MPI] / best[w]);
        }
        printf("# oracle = best fixed smartp2p policy for that workload, chosen after the fact\n");
        printf("# normalized (each policy / oracle):\n%-14s", "workload");
        for (k = 0; k < NPOL; k++) printf(" %9s", pol_name[k]);
        printf("\n");
        for (w = 0; w < NWL; w++) {
            printf("%-14s", wl_name[w]);
            for (k = 0; k < NPOL; k++) printf(" %8.2fx", med[w][k] / best[w]);
            printf("\n");
        }
        printf("%-14s", "WORST CASE");                /* the number that matters for "no tuning needed" */
        for (k = 0; k < NPOL; k++) {
            double worst = 0;
            for (w = 0; w < NWL; w++) if (med[w][k] / best[w] > worst) worst = med[w][k] / best[w];
            printf(" %8.2fx", worst);
        }
        printf("\n");
        if (extra) {
            double cm[NPOL][NPASS];
            printf("# learning curve: W3 mixed, %d passes in a row without forgetting, median of %d, ms\n", NPASS, CREPS);
            printf("# oracle = best fixed policy at that pass (fixed policies ran the same passes)\n");
            for (q = 0; q < NFIXED + 2; q++)
                for (i = 0; i < NPASS; i++) {
                    qsort(curve[q][i], CREPS, sizeof(double), cmp_double);
                    cm[q][i] = curve[q][i][CREPS / 2];
                }
            for (q = NFIXED; q < NFIXED + 2; q++) {
                printf("CURVE %s", pol_name[q]);
                for (i = 0; i < NPASS; i++) printf(" %.3f", cm[q][i] / 1000.0);
                printf("\n");
            }
            printf("CURVE oracle");
            for (i = 0; i < NPASS; i++) {
                double b = 1e300;
                for (q = 0; q < NFIXED; q++) if (cm[q][i] < b) b = cm[q][i];
                printf(" %.3f", b / 1000.0);
            }
            printf("\n");
        }
        fflush(stdout);
    }

    for (i = 0; i < 4; i++) sp_free(reuse_buf[i], 4194304);
    sp_finalize();
    MPI_Finalize();
    return 0;
}
