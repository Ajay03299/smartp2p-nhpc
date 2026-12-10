#!/bin/sh
#PBS -l nodes=2:ppn=1
#PBS -l walltime=00:40:00
#PBS -N spbench_bt2024079
#PBS -j oe

# 5 rounds; inside each round every configuration runs once, back to back on the same
# two nodes, so background noise from other users hits all of them equally
D=/home/student4/BT2024079/project
module load intel-2018
R="mpirun -np 2 -ppn 1 -f $PBS_NODEFILE -genv I_MPI_FABRICS=ofa -genv SP_VERBOSE=1"

echo "allocated nodes:"; cat $PBS_NODEFILE; echo ""
for r in 1 2 3 4 5; do
    for cfg in "mpi reuse" "eager reuse" "write reuse" "read reuse" "adaptive reuse" \
               "mpi fresh" "eager fresh" "write fresh" "read fresh" "adaptive fresh"; do
        echo "=== $cfg round $r $(date +%H:%M:%S) ==="
        $R $D/sp_bench $cfg
    done
done
echo "=== DONE ==="
