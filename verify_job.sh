#!/bin/sh
#PBS -l nodes=2:ppn=1
#PBS -l walltime=00:10:00
#PBS -N spverify_bt2024079
#PBS -j oe

# correctness first: every protocol, cache on/off, fresh/reused buffers, then the stale-cache demo
D=/home/student4/BT2024079/project
module load intel-2018
R="mpirun -np 2 -ppn 1 -f $PBS_NODEFILE -genv I_MPI_FABRICS=ofa"

echo "allocated nodes:"; cat $PBS_NODEFILE; echo ""
echo "=== VERIFY (static/adaptive use RDMA-Write rendezvous) ==="
$R $D/sp_verify
echo ""
echo "=== VERIFY (static/adaptive use RDMA-Read rendezvous) ==="
$R -genv SP_RNDV=read $D/sp_verify
echo ""
echo "=== STALE-CACHE DEMO ==="
$R $D/sp_stale
