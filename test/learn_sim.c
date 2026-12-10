/*
 * learn_sim.c - does the learning switch find the right answer? (unit test)
 *
 * Feeds the real sp_learn_choose / sp_learn_update from smartp2p.h with made-up
 * costs whose right answer is known, so the logic can be checked without a
 * network and without timing noise from the machine:
 *
 *   A  rendezvous 2x cheaper                   (e.g. a big reused buffer)
 *   B  eager 10% cheaper                       (a close call)
 *   C  rendezvous 10% cheaper, +-25% noise, 1% spikes of 10x
 *   D  rendezvous 2x cheaper until message 500, then 3x MORE expensive
 *      (e.g. the receiver became busy): how fast does it notice?
 *   E  rendezvous 2x cheaper until message 500, then eager becomes 3x cheaper
 *      than before: the protocol NOT in use got better, which only a
 *      re-check can discover
 *
 * For each: share of messages on the right protocol, and extra cost compared
 * with always picking the right one ("regret"). Prints PASS/FAIL per check.
 *
 *   on the cluster: built by build.sh, run as ./learn_sim (no mpirun needed)
 *   locally:        mpicc -std=gnu99 -O2 -I.. -o learn_sim learn_sim.c mockverbs.c && ./learn_sim
 */
#include "smartp2p.h"

#define N 1000

static uint64_t rng = 42;
static double urand(void) {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return (double)(rng >> 11) / 9007199254740992.0;
}

/* cost of one message: base * (1 +- noise), and with probability spike a 10x outlier */
static double draw(double base, double noise, double spike) {
    double x = base * (1.0 + noise * (2.0 * urand() - 1.0));
    if (urand() < spike) x *= 10.0;
    return x;
}

static int fails;

static void check(const char *what, int ok) {
    printf("    %-58s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) fails++;
}

/* run one scenario; costs in ns per byte for eager (e) and rendezvous (r), before/after message `change` */
static void scenario(const char *name, double e0, double r0, double e1, double r1, int change,
                     double noise, double spike, double min_right, double max_regret) {
    static char buf[1];
    double paid = 0, best = 0;
    int i, right = 0, noticed = -1, run = 0;

    memset(sp.lrn, 0, sizeof(sp.lrn));
    sp.cache_on = 0;                                    /* every message is the same situation */
    sp.rndv = SP_P_WRITE;
    for (i = 0; i < N; i++) {
        double e = i < change ? e0 : e1, r = i < change ? r0 : r1;
        int p = sp_learn_choose(buf, 524288);
        int rndv = p != SP_P_EAGER;
        double cost = draw(rndv ? r : e, noise, spike);
        sp_learn_update(sp.d_ctx, sp.d_arm, cost, sp.d_reason == SP_R_EXPLORE);
        paid += rndv ? r : e;                           /* count the true cost, not the noisy one */
        best += e < r ? e : r;
        if (rndv == (r < e)) right++;
        if (i >= change && noticed < 0) {                /* first of 5 right choices in a row after the change */
            run = (rndv == (r < e) && sp.d_reason == SP_R_LEARNED) ? run + 1 : 0;
            if (run == 5) noticed = i - change - 4;
        }
    }
    printf("%s\n    right protocol %5.1f%% of messages, regret %5.2f%%", name, 100.0 * right / N, 100.0 * (paid / best - 1.0));
    if (change < N) printf(", noticed the change after %d messages", noticed);
    printf("\n");
    if (min_right > 0) check("mostly picks the right protocol", 100.0 * right / N >= min_right);
    check("extra cost versus always right is small", 100.0 * (paid / best - 1.0) <= max_regret);
    if (change < N) check("notices the change within 70 messages", noticed >= 0 && noticed <= 70);
}

int main(void) {
    printf("# learning switch unit test: %d messages per scenario, known costs\n", N);
    /* thresholds: A/B are noise-free, so only the planned re-checks may be wrong
       (about 2% of messages); C is a close call in heavy noise: it cannot always
       tell them apart (it is right about 3 times in 4), but a wrong pick costs at
       most 10%, so only the extra cost is checked (at most half the gap);
       D/E include the messages before the change was noticed */
    scenario("A  rendezvous 2x cheaper", 1.0, 0.5, 1.0, 0.5, N, 0.0, 0.0, 97.0, 2.5);
    scenario("B  eager 10% cheaper", 0.50, 0.55, 0.50, 0.55, N, 0.0, 0.0, 97.0, 1.0);
    scenario("C  rendezvous 10% cheaper, +-25% noise, 1% spikes", 1.0, 0.9, 1.0, 0.9, N, 0.25, 0.01, 0.0, 5.0);
    scenario("D  rendezvous 2x cheaper, then 3x dearer from message 500", 1.0, 0.5, 1.0, 3.0, 500, 0.10, 0.0, 95.0, 5.0);
    scenario("E  rendezvous 2x cheaper, then eager 3x cheaper from message 500", 1.0, 0.5, 0.33, 0.5, 500, 0.10, 0.0, 95.0, 5.0);
    printf("RESULT: %s (%d failed checks)\n", fails ? "FAIL" : "ALL PASS", fails);
    return fails ? 1 : 0;
}
