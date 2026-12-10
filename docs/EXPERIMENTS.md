# Experiments

Every number in the report comes from **one job**, `final_job.sh`, run on 25 Nov 2026 (13:24–13:29 IST). Its raw output is `results/results_final_2026-11-25.txt`, and `analysis/analyze.py` turns it into `results/summary.md` and the 9 figures.

## Environment

| item | value |
|---|---|
| Cluster | IIIT-B NHPC cluster, master `172.16.201.12`, PBS Pro |
| Nodes used | 2 compute nodes (`compute00`, `compute01`), 1 rank per node |
| CPU | Intel Xeon E5-2630 v4 @ 2.20 GHz |
| Network | InfiniBand, device `mlx5_0`, firmware 10.10.5020, active MTU 4096, `max_qp_rd_atom` 16 |
| Software | MLNX_OFED 4.3-1.0.1.0, Intel MPI 2018 (`module load intel-2018`), launched with `-genv I_MPI_FABRICS=ofa` |
| Compiler | `mpicc -std=gnu99 -O2 -Wall ... -libverbs` (see `build.sh`) |

## Method (applies to all experiments)

- **Interleaving.** The cluster is shared, so background noise comes and goes. Policies are never run as one long block each: every repetition runs every policy once, and the order is rotated between repetitions. Noise then hits all policies alike.
- **Medians.** Latency uses the median of each run's median (5 rounds). Workloads use the median of 5 repetitions per run, and the whole workload program runs 3 times.
- **Cold start.** Every workload starts with an empty registration cache and no learned state (`sp_reset_learning`). The adaptive switch's startup calibration is not counted in workload times; the learner gets no calibration at all.
- **Oracle.** For each workload, the oracle is the best **fixed** smartp2p policy (always eager, always rendezvous, or a static threshold of 8 K, 16 K, 64 K, 256 K or 1 M), chosen after seeing the results. A switch's score is its time ÷ the oracle's time. Its **worst case over all workloads** is what "no tuning needed" means.
- **Fresh vs reused buffers.** "Fresh" means a never-used buffer for every message (allocated and touched before the clock starts), so the cache can never hit. "Reused" means the same buffer every time.

## The experiments

| # | Program | What it measures | Why |
|---|---|---|---|
| 1 | `sp_verify` (×2: write and read rendezvous) | Every protocol × cache on/off × fresh/reused buffers: 22 sizes from 0 B to 4 MB, 3 rounds, both directions. Every byte, the reported length, and 64 guard bytes past the end are checked. | Nothing else counts if the data is wrong. |
| 2 | `sp_stale` | 1 MB sent, memory replaced at the same address, sent again: without and with invalidation. | Shows the cache bug is real on the hardware. |
| 3 | `learn_sim` | Learner on known costs (5 scenarios). | Checks the learning logic without network noise. |
| 4 | `sp_bench` × 12 configs × 5 rounds | One-way latency, 1 B–4 MB plus 3·2^k sizes: Intel MPI, eager, RDMA-Write, RDMA-Read, adaptive, learn, each with reused and fresh buffers. | Reproduction (ICS'03 trends), the cost of registration, data for the cost model. |
| 5 | `sp_overlap` × 3 rounds | Overlap % for eager, write, write+poll and read at 64 K–4 M. | Reproduction of Sur et al. (PPoPP'06). |
| 6 | `sp_workload` × 3 | 8 workloads × 10 policies; round 1 also prints decision traces and the learning curve. | The main evaluation of both switches. |
| 7 | `sp_workload` ablations | The same with `SP_LATE=0`, `SP_REUSE=0`, `SP_BURST=0`, and with `SP_RNDV=read`. | Does every rule earn its place? |

### Workloads (`sp_workload.c`)

| | Workload | What it represents |
|---|---|---|
| W1 | 100 ping-pongs of 512 KB, same buffer | a solver exchanging the same halo every step |
| W2 | 100 ping-pongs of 512 KB, a new buffer each time | an application allocating temporary buffers |
| W3 | 300 ping-pongs, 4 KB–4 MB (log-uniform), 70% from 4 reused buffers, 30% fresh | a realistic mix |
| W4 | 300 ping-pongs of 64 KB, same buffer | medium messages, reused |
| W5 | 20 × (32 back-to-back 128 KB sends, then an ack) | streaming |
| W6 | Receiver computes 100 µs before each receive, 30 × 128 KB; metric is the time the **sender** is blocked | a slow consumer |
| W7 | 10 × (16 back-to-back 1 MB sends, then an ack) | streaming large data |
| W8 | 50 × (256 KB request; receiver computes 200 µs, receives, answers 4 B) | a busy server; only the "receiver is behind" rule can help |

### Cost model (`analysis/analyze.py`)

T(n) = α + n/β (Hockney / α-β model from the course slides). Fitted by least squares per regime on the power-of-two sizes only, then checked on the 3·2^k sizes, which the fit never saw.

- **Regimes:** eager in one slot (≤ 128 KB); eager chunked (≥ 256 KB); rendezvous write and read, registered and fresh; Intel MPI below and above its own switch.
- **Uses of the fitted lines:** predicting where rendezvous starts to win, and the window where fresh-buffer rendezvous wins. Subtracting registered from fresh gives the cost of registration on the critical path.

## Results

The full tables are in `results/summary.md`; the figures are in `results/figures/`.

| Figure | Shows |
|---|---|
| fig1_latency | latency vs size for every protocol, reused and fresh buffers |
| fig2_floor | what the cache does to rendezvous at small sizes |
| fig3_crossover | rendezvous ÷ eager time: measured vs cost model |
| fig4_overlap | sender overlap per protocol (Sur et al.) |
| fig5_workloads | every policy on every workload ÷ oracle |
| fig6_worstcase | worst case: adaptive, its ablations, fixed thresholds, learn, Intel MPI |
| fig7_model_fit | cost-model lines over measured points |
| fig8_learning_curve | W3 five times without forgetting: adaptive, learn, oracle per pass |
| fig9_decisions | what the learner chose message by message, and why |

**Key findings:**
1. **Registration is the hidden cost** (11.7 µs + 25.4 µs/MB). With fresh buffers (no cache hit possible), rendezvous beats eager only in a window from about 87 KB to 569 KB. With the cache, it wins at every size from about 13 KB.
2. **The right protocol depends on more than size.** The decision table differs for registered buffers (`RRRRRRRRR`) and fresh buffers (`EEERRREEE`), which no single threshold can express.
3. **The cost model predicts the switch points** within about 25% of the measured sizes (16 K vs 13 K; 103–518 K vs 87–569 K), from straight-line fits with 0.3–2.8% mean error.
4. **RDMA-Read rendezvous lets the sender work during the transfer;** RDMA-Write does not, unless the application polls. This matches the PPoPP'06 argument.
5. **Adaptive worst case is 1.15×,** against 1.30× for the best fixed threshold and 2.19× for Intel MPI. All three rules matter (ablations: 1.30×, 1.18×, 1.15×).
6. **The learner reaches 1.015–1.035× on 7 of 8 workloads** with zero tuning, but 1.54× on W6, where trying is expensive. That is a clear, explainable limitation and the first item of the extension plan.
7. **Intel MPI 2018 is faster than us for small and medium messages,** thanks to its tuned eager path: for example 20.4 vs 22.7 µs at 64 KB, and 0.90× on W4. Our rendezvous is faster from about 512 KB up (27% less time at 1 MB).

## Re-check on 29 Nov 2026

Before submitting, the cluster copy was checked once more. Its file checksums match the tested code, it rebuilds cleanly, and `learn_sim` passes (ALL PASS). `verify_job.sh` (job 33368) also passed: write rendezvous ALL PASS (24 groups, 0 bad bytes), read rendezvous ALL PASS (24 groups, 0 bad bytes), and the stale-cache demo gave STALE, then CORRECT.

## Threats to validity

- **Shared cluster.** Other users' jobs add noise. Interleaving and medians reduce it, and the three workload runs agree to within about 0.01×.
- **Only 2 nodes and 2 ranks.** Results say nothing about many-to-one traffic.
- **The oracle is chosen after the fact.** That favours the fixed policies, so the switches are compared against a strong baseline.
- **W6 uses a different metric** (sender blocked time), so its ratios are not wall-clock times.
- **Intel MPI settings were left at their defaults.** We did not tune its eager threshold or registration cache.
- **The software stand-in (`test/mockverbs.c`)** was used only for correctness while developing; no performance number comes from it.

## How to reproduce

```sh
# on the cluster, in ~/BT2024079/project (the job scripts use that path)
module load intel-2018
sh build.sh
qsub final_job.sh                      # ~7 minutes on 2 nodes
cp $(ls -t ~/.pbs_route/output/*.out | head -1) results_final.txt
sh summarize_workloads.sh results_final.txt

# anywhere with python3 + numpy + matplotlib
python3 analysis/analyze.py results_final.txt out/
```
