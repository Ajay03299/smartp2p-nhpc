#!/bin/sh
# usage: sh make_tables.sh results_bench.txt
# median (across rounds) of each run's median one-way latency, one table per buffer mode
IN=${1:-results_bench.txt}
for B in reuse fresh; do
awk -v B="$B" '
function med(n,   i, j, t) {
    for (i = 2; i <= n; i++) { t = a[i]; j = i - 1; while (j >= 1 && a[j] > t) { a[j + 1] = a[j]; j-- } a[j + 1] = t }
    return (n % 2) ? a[(n + 1) / 2] : (a[n / 2] + a[n / 2 + 1]) / 2
}
/^=== / { p = $2; buf = $3; next }
NF == 3 && $1 ~ /^[0-9]+$/ && buf == B {
    k = p SUBSEP $1; n[k]++; v[k, n[k]] = $2
    if (!($1 in seen)) { seen[$1] = 1; order[++ns] = $1 }
}
END {
    split("mpi eager write read adaptive", P, " ")
    printf "# one-way latency in microseconds (median of per-run medians), buffers=%s\n", B
    printf "%10s %10s %10s %11s %10s %10s %7s\n", "size", "IntelMPI", "eager", "rndv-write", "rndv-read", "adaptive", "rounds"
    for (i = 1; i <= ns; i++) {
        s = order[i]; printf "%10s", s
        for (j = 1; j <= 5; j++) {
            k = P[j] SUBSEP s; m = n[k]
            if (!m) { printf " %10s", "-"; continue }
            for (q = 1; q <= m; q++) a[q] = v[k, q]
            printf (j == 3 ? " %11.2f" : " %10.2f"), med(m)
        }
        printf " %7d\n", n["eager" SUBSEP s]
    }
}' "$IN"
echo ""
done
echo "# what the adaptive policy measured at startup (one line per distinct result)"
echo "#   letters are sizes 16K 32K 64K 128K 256K 512K 1M 2M 4M; E = eager wins, R = rendezvous wins"
grep "^# smartp2p: proto=adaptive" "$IN" | sed 's/.*cached=\([^ ]*\) fresh=\([^ ]*\).*/#   registered buffers: \1    fresh buffers: \2/' | sort | uniq -c
echo ""
echo "# registration cost seen by the library (rank 0, fresh-buffer runs register every message; averaged over all sizes):"
grep "^# stats\[write-fresh\]\|^# stats\[read-fresh\]" "$IN" | sed 's/.*reg_avg_us=\([^ ]*\).*dereg_avg_us=\([^ ]*\).*/#   avg ibv_reg_mr \1 us, avg ibv_dereg_mr \2 us/' | sort | uniq -c | head -10
