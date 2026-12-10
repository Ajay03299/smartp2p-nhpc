# smartp2p - results summary

Nodes: compute00.local, compute01.local. Run: Wed Nov 25 13:24:32 IST 2026 to Wed Nov 25 13:29:45 IST 2026.

## Correctness

- RESULT: ALL PASS (24 groups, 0 bad bytes)
- RESULT: ALL PASS (24 groups, 0 bad bytes)
- stale-cache demo: verdict: STALE - receiver got the OLD data (silent corruption)
- stale-cache demo: verdict: CORRECT - receiver got the new data

## Latency at key sizes (one-way µs, median of per-round medians)

**Buffers: reuse**

| size | Intel MPI | eager | RDMA-Write | RDMA-Read | adaptive | learn |
|---:|---:|---:|---:|---:|---:|---:|
| 1B | 1.56 | 1.94 | 4.95 | 4.05 | 1.70 | 1.94 |
| 4K | 3.78 | 4.63 | 6.85 | 6.11 | 4.37 | 4.60 |
| 16K | 7.42 | 10.67 | 10.02 | 9.29 | 10.04 | 10.04 |
| 64K | 20.44 | 29.57 | 22.71 | 22.04 | 22.76 | 27.12 |
| 256K | 71.75 | 93.58 | 72.32 | 71.61 | 72.36 | 72.36 |
| 1M | 373.11 | 297.99 | 270.84 | 270.04 | 271.11 | 271.27 |
| 4M | 1396.94 | 1091.27 | 1064.98 | 1064.36 | 1064.94 | 1064.90 |

**Buffers: fresh**

| size | Intel MPI | eager | RDMA-Write | RDMA-Read | adaptive | learn |
|---:|---:|---:|---:|---:|---:|---:|
| 1B | 1.61 | 1.89 | 17.62 | 15.86 | 1.75 | 1.96 |
| 4K | 4.21 | 4.62 | 16.31 | 15.60 | 4.47 | 4.82 |
| 16K | 8.17 | 10.90 | 20.90 | 20.36 | 11.09 | 11.34 |
| 64K | 20.91 | 31.58 | 35.51 | 34.93 | 31.92 | 32.13 |
| 256K | 71.86 | 96.30 | 89.85 | 89.35 | 90.35 | 96.98 |
| 1M | 363.14 | 298.85 | 309.83 | 309.13 | 299.35 | 299.63 |
| 4M | 1324.76 | 1092.29 | 1176.85 | 1176.92 | 1092.73 | 1092.73 |

## Cost model T(n) = α + n/β

Fitted on power-of-two sizes; checked on the 3·2^k sizes it never saw.

| regime | sizes | α (µs) | β (GB/s) | R² | held-out error (mean / max) |
|---|---|---:|---:|---:|---:|
| eager, one slot (<=128 KB) | 16K–128K | 3.31 | 2.42 | 0.9991 | 0.9% / 2.1% |
| eager, chunked (>=256 KB) | 256K–4M | 30.29 | 3.95 | 1.0000 | 0.4% / 0.8% |
| RDMA-Write rendezvous, registered | 16K–4M | 6.09 | 3.96 | 1.0000 | 0.3% / 1.6% |
| RDMA-Read rendezvous, registered | 16K–4M | 5.38 | 3.96 | 1.0000 | 0.3% / 1.1% |
| RDMA-Write rendezvous, fresh | 16K–4M | 17.78 | 3.61 | 1.0000 | 0.6% / 2.4% |
| RDMA-Read rendezvous, fresh | 16K–4M | 17.25 | 3.61 | 1.0000 | 0.4% / 1.7% |
| Intel MPI, <=384 KB | 16K–384K | 3.40 | 3.83 | 0.9999 | 2.8% / 5.1% |
| Intel MPI, >=512 KB | 512K–4M | 36.52 | 3.07 | 0.9998 | 1.2% / 2.1% |

Registration paid on the critical path (fresh minus registered): about 11.7 µs fixed + 25.4 µs per MB.

## Eager vs rendezvous crossover: measured vs predicted by the model

| buffers | measured | predicted by the cost model |
|---|---|---|
| reuse | rendezvous starts winning at ~13K | rendezvous starts winning at ~16K |
| fresh | rendezvous starts winning at ~87K; eager wins again at ~569K | rendezvous starts winning at ~103K; eager wins again at ~518K |

## Sender-side overlap (%, median over rounds)

| variant | 64K | 256K | 1M | 4M |
|---|---:|---:|---:|---:|
| eager | 74.5 | 68.3 | 60.0 | 49.1 |
| write | 7.8 | 2.3 | 0.7 | 0.2 |
| write+poll | 89.1 | 96.7 | 99.2 | 99.8 |
| read | 94.6 | 98.3 | 99.7 | 99.9 |

## Workloads: time ÷ best fixed policy (median of 3 runs)

| workload | eager | rndv | st-8K | st-16K | st-64K | st-256K | st-1M | adaptive | learn | IntelMPI |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| W1 reuse-512K | 1.19 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.18 | 1.00 | 1.02 | 1.47 |
| W2 fresh-512K | 1.00 | 1.01 | 1.01 | 1.01 | 1.01 | 1.01 | 1.00 | 1.01 | 1.02 | 1.26 |
| W3 mixed | 1.00 | 1.04 | 1.04 | 1.03 | 1.02 | 1.03 | 1.05 | 0.98 | 1.03 | 1.22 |
| W4 reuse-64K | 1.30 | 1.00 | 1.00 | 1.00 | 1.00 | 1.30 | 1.30 | 1.01 | 1.02 | 0.90 |
| W5 stream-128K | 1.00 | 1.18 | 1.18 | 1.18 | 1.18 | 1.00 | 1.00 | 1.01 | 1.02 | 0.99 |
| W6 slow-recv* | 1.00 | 2.89 | 2.89 | 2.90 | 2.90 | 1.01 | 1.01 | 1.15 | 1.54 | 2.19 |
| W7 stream-1M | 1.00 | 1.02 | 1.02 | 1.02 | 1.02 | 1.02 | 1.02 | 1.00 | 1.02 | 1.36 |
| W8 busy-recv | 1.00 | 1.17 | 1.15 | 1.15 | 1.15 | 1.15 | 1.00 | 1.02 | 1.02 | 1.01 |
| **WORST CASE** | **1.30** | **2.89** | **2.89** | **2.90** | **2.90** | **1.30** | **1.30** | **1.15** | **1.54** | **2.19** |

## Rule ablations (worst case of adaptive over all workloads)

| variant | adaptive worst case | per-workload adaptive/oracle |
|---|---:|---|
| adaptive (all rules) | 1.15 | W1=1.00, W2=1.01, W3=0.98, W4=1.01, W5=1.01, W6=1.15, W7=1.00, W8=1.02 |
| ablation: no receiver-is-behind rule | 1.15 | W1=1.00, W2=1.01, W3=0.98, W4=1.01, W5=1.01, W6=1.14, W7=1.00, W8=1.15 |
| ablation: no register-on-second-use rule | 1.30 | W1=1.00, W2=1.01, W3=0.98, W4=1.30, W5=1.02, W6=1.15, W7=1.00, W8=1.02 |
| ablation: no burst rule | 1.18 | W1=1.00, W2=1.01, W3=0.98, W4=1.01, W5=1.18, W6=0.86, W7=1.02, W8=1.02 |
| variant: RDMA-Read rendezvous | 1.13 | W1=1.00, W2=1.00, W3=0.98, W4=1.00, W5=1.01, W6=1.13, W7=1.00, W8=1.02 |

Decision tables learned at startup (sizes 16K…4M; E = eager, R = rendezvous; registered / fresh): `RRRRRRRRR / EEERRREEE`

## Learning switch (learn) vs hand-written rules (adaptive)

Worst case over all workloads: learn **1.54×**, adaptive 1.15×, best fixed threshold (eager) 1.30×. Every workload starts from zero knowledge for learn; adaptive's startup calibration is not counted in the workload times.

| workload | learn | adaptive |
|---|---:|---:|
| W1 reuse-512K | 1.02 | 1.00 |
| W2 fresh-512K | 1.02 | 1.01 |
| W3 mixed | 1.03 | 0.98 |
| W4 reuse-64K | 1.02 | 1.01 |
| W5 stream-128K | 1.02 | 1.01 |
| W6 slow-recv* | 1.54 | 1.15 |
| W7 stream-1M | 1.02 | 1.00 |
| W8 busy-recv | 1.02 | 1.02 |

Learner counters (last repetition, first run): `stats[learn, last repetition] rank=0 eager=972 write=708 read=0 hit=1158 miss=145 evict=11 reuse_promote=0 late_switch=0 burst_switch=0 explore=62 reg_n=145 reg_avg_us=35.52 dereg_n=145 dereg_avg_us=53.26`

## Learning curve: W3 mixed, 5 passes without forgetting (ms, and ÷ best fixed per pass)

| policy | pass 1 | pass 2 | pass 3 | pass 4 | pass 5 |
|---|---:|---:|---:|---:|---:|
| adaptive | 114.35 (0.98×) | 112.47 (0.96×) | 111.18 (0.96×) | 111.18 (0.96×) | 111.17 (0.96×) |
| learn | 121.15 (1.04×) | 116.67 (1.00×) | 115.41 (0.99×) | 116.60 (1.00×) | 117.23 (1.01×) |
| oracle | 116.91 (1.00×) | 116.64 (1.00×) | 116.30 (1.00×) | 116.31 (1.00×) | 116.22 (1.00×) |

## Learning switch unit test (known costs, no network)

```
# learning switch unit test: 1000 messages per scenario, known costs
A  rendezvous 2x cheaper
    right protocol  98.0% of messages, regret  2.00%
    mostly picks the right protocol                            PASS
    extra cost versus always right is small                    PASS
B  eager 10% cheaper
    right protocol  98.0% of messages, regret  0.20%
    mostly picks the right protocol                            PASS
    extra cost versus always right is small                    PASS
C  rendezvous 10% cheaper, +-25% noise, 1% spikes
    right protocol  90.8% of messages, regret  1.02%
    extra cost versus always right is small                    PASS
D  rendezvous 2x cheaper, then 3x dearer from message 500
    right protocol  97.8% of messages, regret  3.47%, noticed the change after 2 messages
    mostly picks the right protocol                            PASS
    extra cost versus always right is small                    PASS
    notices the change within 70 messages                      PASS
E  rendezvous 2x cheaper, then eager 3x cheaper from message 500
    right protocol  97.0% of messages, regret  2.18%, noticed the change after 12 messages
    mostly picks the right protocol                            PASS
    extra cost versus always right is small                    PASS
    notices the change within 70 messages                      PASS
RESULT: ALL PASS (0 failed checks)
```

