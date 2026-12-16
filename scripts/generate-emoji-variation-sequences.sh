#!/usr/bin/sh

set -eu

if [ $# -ne 2 ]; then
    echo "usage: $0 INPUT OUTPUT" >&2
    exit 1
fi

input=$1
output=$2

hex2dec='
function hex2dec(s,   i, c, d, n) {
    n = 0
    s = tolower(s)
    for (i = 1; i <= length(s); i++) {
        c = substr(s, i, 1)
        d = index("0123456789abcdef", c) - 1
        if (d < 0)
            return -1
        n = n * 16 + d
    }
    return n
}
'

awk "$hex2dec"'
/^[[:space:]]*$/ { next }
/^#/ { next }
{
    cps = $0
    sub(/;.*/, "", cps)
    sub(/^[[:space:]]+/, "", cps)
    sub(/[[:space:]]+$/, "", cps)
    n = split(cps, f, /[[:space:]]+/)
    if (n != 2) {
        print "emoji variation sequences with more than one base codepoint: " cps > "/dev/stderr"
        exit 1
    }
    cp = hex2dec(f[1])
    vs = hex2dec(f[2])
    if (vs != 0xfe0e && vs != 0xfe0f) {
        print "unexpected variation selector: " f[2] > "/dev/stderr"
        exit 1
    }
    if (!(cp in seen)) {
        seen[cp] = 1
        order[++count] = cp
    }
    if (vs == 0xfe0e)
        vs15[cp] = 1
    else
        vs16[cp] = 1
}
END {
    for (i = 1; i <= count; i++)
        print order[i], (vs15[order[i]] ? 1 : 0), (vs16[order[i]] ? 1 : 0)
}
' "$input" | sort -n | awk '
{
    cp = $1
    v15 = $2
    v16 = $3

    if (n == 0) {
        start = cp
        end = cp
        s15 = v15
        s16 = v16
        n = 1
        next
    }

    if (end + 1 == cp && s15 == v15 && s16 == v16) {
        end = cp
    } else {
        e_start[++e_count] = start
        e_end[e_count] = end
        e_vs15[e_count] = s15
        e_vs16[e_count] = s16
        start = cp
        end = cp
        s15 = v15
        s16 = v16
    }
}
END {
    if (n > 0) {
        e_start[++e_count] = start
        e_end[e_count] = end
        e_vs15[e_count] = s15
        e_vs16[e_count] = s16
    }

    print "#pragma once"
    print "#include <stdint.h>"
    print "#include <stdbool.h>"
    print ""
    print "struct emoji_vs {"
    print "    uint32_t start:21;"
    print "    uint32_t end:21;"
    print "    bool vs15:1;"
    print "    bool vs16:1;"
    print "} __attribute__((packed));"
    print "_Static_assert(sizeof(struct emoji_vs) == 6, \"unexpected struct size\");"
    print ""
    print "#if defined(FOOT_GRAPHEME_CLUSTERING)"
    print ""
    printf "static const struct emoji_vs emoji_vs[%d] = {\n", e_count
    for (i = 1; i <= e_count; i++) {
        print "    {"
        printf "        .start = 0x%X,\n", e_start[i]
        printf "        .end = 0x%x,\n", e_end[i]
        printf "        .vs15 = %s,\n", (e_vs15[i] ? "true" : "false")
        printf "        .vs16 = %s,\n", (e_vs16[i] ? "true" : "false")
        print "    },"
    }
    print "};"
    print ""
    print "#endif  /* FOOT_GRAPHEME_CLUSTERING */"
}
' > "$output"
