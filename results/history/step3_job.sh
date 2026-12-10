#!/bin/sh
#PBS -l nodes=2:ppn=1
#PBS -l walltime=00:40:00
#PBS -N spstep3_bt2024079
#PBS -j oe

# after the step-2 fixes: correctness, a latency spot-check, then the workload
# evaluation (now 7 workloads, each starting cold) with one ablation per rule
D=/home/student4/BT2024079/project
module load intel-2018
R="mpirun -np 2 -ppn 1 -f $PBS_NODEFILE -genv I_MPI_FABRICS=ofa"

echo "allocated nodes:"; cat $PBS_NODEFILE; echo ""
echo "=== VERIFY ==="
$R $D/sp_verify | tail -2
$R -genv SP_RNDV=read $D/sp_verify | tail -1
echo ""; echo "=== STALE-CACHE DEMO ==="
$R $D/sp_stale | grep -i "part\|verdict"

for cfg in "adaptive reuse" "adaptive fresh"; do
    echo ""; echo "=== $cfg round 1 ==="
    $R $D/sp_bench $cfg
done

for r in 1 2 3; do
    echo ""; echo "=== WORKLOAD adaptive (all rules) round $r ==="
    $R -genv SP_VERBOSE=1 $D/sp_workload
done
echo ""; echo "=== WORKLOAD ablation: no receiver-is-behind rule ==="
$R -genv SP_LATE=0 $D/sp_workload
echo ""; echo "=== WORKLOAD ablation: no register-on-second-use rule ==="
$R -genv SP_REUSE=0 $D/sp_workload
echo ""; echo "=== WORKLOAD ablation: no burst rule ==="
$R -genv SP_BURST=0 $D/sp_workload
echo ""; echo "=== WORKLOAD variant: burst rule only up to 256 KB ==="
$R -genv SP_BURST_MAX=262144 $D/sp_workload
echo ""; echo "=== WORKLOAD variant: RDMA-Read rendezvous ==="
$R -genv SP_RNDV=read $D/sp_workload
echo ""; echo "=== DONE ==="
