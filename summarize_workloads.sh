#!/bin/sh
# usage: sh summarize_workloads.sh results_final.txt
# one line per workload run: worst case of adaptive (table + rules), of learn
# (learning switch), of the best fixed policy and of Intel MPI, all relative to
# the per-workload oracle; then adaptive/oracle and learn/oracle per workload.
# Ends with the learning curve (W3 run 5 times without forgetting).
IN=${1:-results_final.txt}
awk '
/^=== WORKLOAD/ { title = $0; sub(/^=== WORKLOAD /, "", title); sub(/ ===$/, "", title); nh = 0; per = ""; lper = ""; next }
title != "" && /^workload/ {                       # header lines: remember column names
    nh++
    if (nh == 2) { for (i = 2; i <= NF; i++) col[i - 1] = $i; ncol = NF - 1 }
    next
}
title != "" && nh == 1 && /^W[0-9]/ { per = per sprintf(" %s=%s", $1, $(NF - 2)); lper = lper sprintf(" %s=%s", $1, $(NF - 1)); next }
title != "" && /^WORST CASE/ {
    bestfixed = 1e9
    for (j = 1; j <= ncol; j++) {
        v = $(j + 2); sub(/x$/, "", v)
        if (col[j] == "adaptive") ad = v
        else if (col[j] == "learn") ln = v
        else if (col[j] == "IntelMPI") mp = v
        else if (v + 0 < bestfixed) { bestfixed = v + 0; bname = col[j] }
    }
    printf "%-42s adaptive %sx | learn %sx | best fixed (%s) %sx | Intel MPI %sx  (worst cases)\n", title, ad, ln, bname, bestfixed, mp
    printf "    adaptive/oracle :%s\n    learn/oracle    :%s\n", per, lper
    title = ""; per = ""; lper = ""
}
/^CURVE/ { print "learning curve (ms per pass): " $0 }
' "$IN"
