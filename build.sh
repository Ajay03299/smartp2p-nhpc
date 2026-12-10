#!/bin/sh
# builds all programs; run "module load intel-2018" first
for p in sp_verify sp_bench sp_stale sp_overlap sp_workload; do
    mpicc -std=gnu99 -O2 -Wall -o $p $p.c -libverbs || { echo "BUILD FAILED: $p"; exit 1; }
done
mpicc -std=gnu99 -O2 -Wall -Wno-unused-function -I. -o learn_sim test/learn_sim.c -libverbs || { echo "BUILD FAILED: learn_sim"; exit 1; }
echo "build OK: sp_verify sp_bench sp_stale sp_overlap sp_workload learn_sim"
