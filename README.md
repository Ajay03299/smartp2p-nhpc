# smartp2p: smarter switching between eager and rendezvous in MPI over InfiniBand

NHPC course project, Ajay Javali (BT2024079), IIIT Bangalore.

**Base paper:** J. Liu, J. Wu, S. P. Kini, P. Wyckoff, D. K. Panda, *High Performance RDMA-Based MPI Implementation over InfiniBand*, ICS 2003 ([PDF](https://nowlab.cse.ohio-state.edu/static/media/publications/abstract/liuj-ics03.pdf)).
**Second paper:** S. Sur, H.-W. Jin, L. Chai, D. K. Panda, *RDMA Read Based Rendezvous Protocol for MPI over InfiniBand: Design Alternatives and Benefits*, PPoPP 2006 ([PDF](https://nowlab.cse.ohio-state.edu/static/media/publications/abstract/surs-ppopp06.pdf)).

---

## The idea in one minute

Sending a message between two computers can be done in two ways:

- **Eager** is like dropping a **letter** in someone's mailbox. You just send it, and they copy it out when they're ready. It's quick for small things, but copying a big parcel takes time.
- **Rendezvous** is like delivering a **sofa**. You phone first ("is there space?"), they say yes, and you carry it straight into the room with no copying. The phone call costs time, but for big things it's worth it.

Before the network card can carry something "straight into the room", the memory has to be **registered**, which is like getting a **parking permit**. Getting a permit every time is slow, so we **keep the permits** (a *registration cache*). If someone moves house and you keep using the old permit, you deliver to the wrong address. Our stale-cache demo shows exactly that bug, and how we prevent it.

MPI libraries pick letter or sofa using **one fixed size limit**. We show that the right choice also depends on whether the buffer already has a permit, on whether the receiver is busy, and on whether messages are coming in a burst. We built two switches that decide **per message**:

1. **adaptive**: measures letter against sofa at startup, then applies three simple rules.
2. **learn**: no table and no rules. It tries both, times them, and keeps using the faster one (a *multi-armed bandit*, a basic idea from machine learning).

## What is in this repo

| Part | What it is | Where |
|---|---|---|
| The library | Raw InfiniBand verbs: eager, RDMA-Write rendezvous, RDMA-Read rendezvous, registration cache, adaptive switch, learning switch. One header file, about 1,360 lines. | `smartp2p.h` |
| Correctness | Byte-for-byte check of every protocol, cache on and off, fresh and reused buffers, both directions. | `sp_verify.c` |
| Stale-cache demo | Shows silent data corruption without cache invalidation, and correct data with it. | `sp_stale.c` |
| Latency | Ping-pong, 1 B to 4 MB, reused and fresh buffers, against Intel MPI. | `sp_bench.c` |
| Overlap | Can the sender compute while a large message moves? (Sur et al.) | `sp_overlap.c` |
| Workloads | 8 workloads × 10 policies (fixed thresholds, adaptive, learn, Intel MPI), plus decision traces and a learning curve. | `sp_workload.c` |
| Learner unit test | Feeds the real learning code known costs and checks that it picks right and notices changes. | `test/learn_sim.c` |
| Software stand-in | Fake verbs library for testing without InfiniBand. Correctness only; its timings mean nothing. | `test/mockverbs.c` |
| Cluster jobs | Build script and PBS jobs; `final_job.sh` produced every number in the report. | `build.sh`, `final_job.sh`, `verify_job.sh` |
| Analysis | Turns the raw cluster output into the tables and 9 figures. | `analysis/analyze.py`, `summarize_workloads.sh` |
| Results | Raw output of the final run, summary tables, figures, earlier runs. | `results/` |
| Docs | Design, experiments, and the log of prompts given to Claude. | `docs/` |
| Report | The 2-page final report (PDF) and its LaTeX source; `analysis/paper_figs.py` draws its results figure from the raw file. | `report/` |

## Main results (2 compute nodes, InfiniBand, final run 25 Nov 2026)

All numbers come from `results/results_final_2026-11-25.txt`. The tables are in `results/summary.md`.

| Question | Answer |
|---|---|
| Is it correct? | Yes. 48 test groups (all 6 protocols × cache on/off × fresh/reused buffers, for both rendezvous kinds) match byte for byte with 0 bad bytes. The learner unit test passes all checks. |
| Does the stale-cache bug really happen? | Yes. Without invalidation the receiver got the **old** data, with no error anywhere. With invalidation it got the correct data. |
| What does registration cost? | About **11.7 µs + 25.4 µs per MB** on the critical path. That's why reused buffers want rendezvous and fresh buffers often don't. |
| Large messages vs Intel MPI 2018 | Our rendezvous takes **27% less time at 1 MB** (271 vs 373 µs) and **24% less at 4 MB** (1065 vs 1397 µs). Intel MPI is as fast or faster up to about 256 KB. |
| Does the cost model T = α + n/β work? | Yes. It was fitted on 2^k sizes and checked on 3·2^k sizes it never saw: errors of 0.3–2.8% on average. It predicts the switch point (~16 KB, against ~13 KB measured) and the window where fresh buffers favour rendezvous (103–518 KB predicted, 87–569 KB measured). |
| Overlap (Sur et al. reproduction) | With RDMA-Read the sender keeps **94.6–99.9%** of the transfer hidden behind its computation. With RDMA-Write it keeps only 0.2–7.8%, unless it polls (89–99.8%). This matches the paper's argument. |
| Adaptive switch vs every fixed threshold (8 workloads) | Worst case **1.15×** of the best choice made after the fact, against **1.30×** for the best fixed threshold and **2.19×** for Intel MPI. On mixed sizes it beats every fixed threshold (0.98×), because it can change protocol from one message to the next. |
| Does every rule matter? | Yes. Turning off "register on second use" gives 1.30× (W4), turning off "burst" gives 1.18× (W5), and turning off "receiver is behind" gives 1.15× on W8. |
| Learning switch (no tuning at all) | Within **1.5–3.5%** of the best choice on 7 of 8 workloads, and level with the best fixed threshold after one pass of experience. Its weak spot is W6 (slow receiver, 1.54×), because trying rendezvous there makes the sender wait. |

Figures: `results/figures/fig1_latency.png` … `fig9_decisions.png`.

## How to build and run

On the cluster (Intel MPI 2018, PBS):

```sh
cd ~/BT2024079/project
module load intel-2018
sh build.sh                 # builds all programs plus learn_sim
./learn_sim | tail -1       # learner unit test, no network needed
qsub verify_job.sh          # correctness + stale-cache demo (~1 min)
qsub final_job.sh           # the whole campaign (~7 min)
```

Then, on any machine with Python 3, numpy and matplotlib:

```sh
python3 analysis/analyze.py results/results_final_2026-11-25.txt out/   # tables + 9 figures
sh summarize_workloads.sh results/results_final_2026-11-25.txt          # worst cases per run
```

Without InfiniBand (correctness only), link against the software stand-in:

```sh
mpicc -std=gnu99 -O2 -I. -o sp_verify_mock sp_verify.c test/mockverbs.c
mpirun -np 2 ./sp_verify_mock
```

Using the library in your own two-rank program:

```c
#include "smartp2p.h"
MPI_Init(&argc, &argv);
sp_init();                       // SP_PROTO=eager|write|read|static|adaptive|learn
char *buf = sp_alloc(n);
if (rank == 0) sp_send(buf, n); else sp_recv(buf, n, NULL);
sp_free(buf, n);                 // also drops the cached registration
sp_finalize();
MPI_Finalize();
```

## What is reproduced and what is new

**Reproduced from the papers**, re-implemented from scratch on raw verbs:
- eager plus RDMA-Write rendezvous, with a registration (pin-down) cache (ICS'03);
- RDMA-Read rendezvous and the sender-overlap comparison (PPoPP'06).

These are trends on today's hardware, not the 2003/2006 numbers.

**Our additions:**
1. A **per-message switch**. It uses a startup calibration table that tracks registered and fresh buffers separately, because with fresh buffers rendezvous wins only in a middle window. On top of that come three rules, each shown to matter by turning it off.
2. A **learning switch** (a two-armed bandit per message situation) that needs no calibration and no rules, with a unit test on known costs.
3. Measurements the papers don't have: the **cost of registration on the critical path**, a **cost model that predicts the switch points**, a **stale-cache corruption demo** on real hardware, a comparison against **Intel MPI 2018**, and a **decision trace** showing why each message got its protocol.

**Honest note on novelty:** libraries expose the switch point as a setting (for example `I_MPI_EAGER_THRESHOLD`), and MVAPICH tunes thresholds per system. In quick searches we did not find a per-message switch that uses buffer registration state and receiver lateness, but that doesn't prove nobody has built one.

## Limitations

- **Two ranks only.** There is one connection, messages arrive in order, and tags and sources are ignored.
- **The cache trusts addresses.** Memory that was used for sending or receiving must be released with `sp_free()` or `sp_cache_invalidate()` first (see `sp_stale.c`).
- **One non-blocking send at a time.** Progress happens only inside library calls; there is no progress thread.
- **The shared cluster is noisy.** Every comparison interleaves policies in rounds and reports medians.

## Plan to extend

1. **Smarter learner.** Re-check the other protocol less often when it was much slower (this fixes W6), and let both ranks share what they learned through the message header.
2. **More ranks.** Add one connection per peer, plus tags and wildcard receives. Then test inside collectives (allreduce built from these sends).
3. **A real application.** Run a stencil or halo exchange, where buffers are reused and receivers are sometimes late.
4. **Hooking into memory release.** Intercept `free`/`munmap` (as MVAPICH does) so users don't have to invalidate by hand.
5. **GPU buffers** (GPUDirect RDMA), where registration is even more expensive.

## How it was made

The code was written by Claude (Anthropic) from Ajay's prompts. Ajay ran and checked every step on the IIIT-B cluster. The full prompt log, what each prompt produced, and what was checked by hand are in [`docs/PROMPTS.md`](docs/PROMPTS.md). Design details are in [`docs/DESIGN.md`](docs/DESIGN.md), and experiment details in [`docs/EXPERIMENTS.md`](docs/EXPERIMENTS.md).
