#!/usr/bin/sh

set -eu

usage() {
    echo "usage: $0 [--iterations=N] FILE..." >&2
    exit 1
}

iterations=20
files=$(mktemp)
trap 'rm -f "$files"' EXIT INT HUP TERM

while [ $# -gt 0 ]; do
    case $1 in
        --iterations=*) iterations=${1#*=} ;;
        --iterations) shift; iterations=$1 ;;
        -h|--help) usage ;;
        --*) echo "unknown option: $1" >&2; usage ;;
        *) printf '%s\n' "$1" >> "$files" ;;
    esac
    shift
done

[ -s "$files" ] || usage

if [ ! -t 1 ]; then
    size=""
else
    size=$(stty size 2>/dev/null) || size=""
fi
rows=${size% *}
cols=${size#* }
[ -n "$size" ] || { rows=0; cols=0; }

times=$(mktemp)
trap 'rm -f "$files" "$times"' EXIT INT HUP TERM

while IFS= read -r f; do
    n=0
    while [ "$n" -lt "$iterations" ]; do
        start=$(date +%s%N)
        cat "$f"
        stop=$(date +%s%N)
        printf '%s %s\n' "$f" $((stop - start)) >> "$times"
        n=$((n + 1))
    done
done < "$files"

printf '\033[J'

awk -v cols="$cols" -v rows="$rows" '
{
    file = $1
    ns = $2
    if (!(file in seen)) {
        seen[file] = 1
        order[++n] = file
    }
    sum[file] += ns
    sq[file] += ns * ns
    count[file]++
}
END {
    for (i = 1; i <= n; i++) {
        f = order[i]
        c = count[f]
        mean = sum[f] / c
        if (c > 1)
            sd = sqrt((sq[f] - c * mean * mean) / (c - 1))
        else
            sd = 0
        np = split(f, p, "/")
        printf "%s: %.3fs ±%.3f\n", p[np], mean / 1e9, sd / 1e9
    }
    printf "cols=%d, lines=%d\n", cols, rows
}
' "$times"
