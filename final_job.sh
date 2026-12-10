#!/bin/sh
#PBS -l nodes=2:ppn=1
#PBS -l walltime=01:00:00
#PBS -N spfinal_bt2024079
#PBS -j oe

# The final measurement campaign: every result in the report comes from this one file.
#   1. correctness (both rendezvous flavours), the stale-cache demo, and the
#      learning switch's unit test (known costs, no network)
#   2. latency, 5 interleaved rounds: Intel MPI, eager, RDMA-Write, RDMA-Read, adaptive,
#      learn, reused and fresh buffers
#   3. sender-side overlap (Sur et al. reproduction), 3 rounds
#   4. adaptive and learn vs fixed thresholds vs Intel MPI on 8 workloads, 3 rounds
#      (round 1 also prints every decision and the learning curve), plus one
#      ablation per rule and the RDMA-Read variant
D=/home/student4/BT2024079/project
module load intel-2018
R="mpirun -np 2 -ppn 1 -f $PBS_NODEFILE -genv I_MPI_FABRICS=ofa"

echo "allocated nodes:"; cat $PBS_NODEFILE
echo "started: $(date)"; echo ""

echo "=== VERIFY write ==="
$R $D/sp_verify
echo ""; echo "=== VERIFY read ==="
$R -genv SP_RNDV=read $D/sp_verify
echo ""; echo "=== STALE ==="
$R $D/sp_stale
echo ""; echo "=== LEARN UNIT TEST ==="
$D/learn_sim

for r in 1 2 3 4 5; do
    for cfg in "mpi reuse" "eager reuse" "write reuse" "read reuse" "adaptive reuse" "learn reuse" \
               "mpi fresh" "eager fresh" "write fresh" "read fresh" "adaptive fresh" "learn fresh"; do
        echo ""; echo "=== $cfg round $r ==="
        $R -genv SP_VERBOSE=1 $D/sp_bench $cfg
    done
done

for r in 1 2 3; do
    echo ""; echo "=== OVERLAP round $r ==="
    $R $D/sp_overlap
done

for r in 1 2 3; do
    echo ""; echo "=== WORKLOAD adaptive (all rules) round $r ==="
    X=0; [ $r -eq 1 ] && X=1                  # round 1: also every decision + learning curve
    $R -genv SP_VERBOSE=1 -genv SP_WL_EXTRA=$X $D/sp_workload
done
echo ""; echo "=== WORKLOAD ablation: no receiver-is-behind rule ==="
$R -genv SP_LATE=0 $D/sp_workload
echo ""; echo "=== WORKLOAD ablation: no register-on-second-use rule ==="
$R -genv SP_REUSE=0 $D/sp_workload
echo ""; echo "=== WORKLOAD ablation: no burst rule ==="
$R -genv SP_BURST=0 $D/sp_workload
echo ""; echo "=== WORKLOAD variant: RDMA-Read rendezvous ==="
$R -genv SP_RNDV=read $D/sp_workload

echo ""; echo "finished: $(date)"
echo "=== DONE ==="
