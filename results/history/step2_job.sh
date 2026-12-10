#!/bin/sh
#PBS -l nodes=2:ppn=1
#PBS -l walltime=00:40:00
#PBS -N spstep2_bt2024079
#PBS -j oe

# 1) re-check correctness (the library changed), 2) latency again with the new
# calibration table, 3) overlap test (Sur et al.), 4) adaptive vs every fixed
# threshold on six workloads, plus ablations
D=/home/student4/BT2024079/project
module load intel-2018
R="mpirun -np 2 -ppn 1 -f $PBS_NODEFILE -genv I_MPI_FABRICS=ofa"

echo "allocated nodes:"; cat $PBS_NODEFILE; echo ""
echo "=== VERIFY ==="
$R $D/sp_verify | tail -2
$R -genv SP_RNDV=read $D/sp_verify | tail -1

# re-measure latency with the new calibration table and OS-fresh buffers
for r in 1 2 3; do
    for cfg in "eager reuse" "write reuse" "adaptive reuse" "eager fresh" "write fresh" "read fresh" "adaptive fresh"; do
        echo ""; echo "=== $cfg round $r ==="
        $R -genv SP_VERBOSE=1 $D/sp_bench $cfg
    done
done

for r in 1 2 3; do
    echo ""; echo "=== OVERLAP round $r ==="
    $R $D/sp_overlap
done

for r in 1 2 3; do
    echo ""; echo "=== WORKLOAD adaptive (full) round $r ==="
    $R -genv SP_VERBOSE=1 $D/sp_workload
done

echo ""; echo "=== WORKLOAD ablation: without the receiver-is-behind rule ==="
$R -genv SP_LATE=0 $D/sp_workload
echo ""; echo "=== WORKLOAD ablation: without the register-on-second-use rule ==="
$R -genv SP_REUSE=0 $D/sp_workload
echo ""; echo "=== WORKLOAD with RDMA-Read rendezvous ==="
$R -genv SP_RNDV=read $D/sp_workload
echo ""; echo "=== DONE ==="
