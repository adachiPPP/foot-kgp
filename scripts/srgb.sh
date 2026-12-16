#!/usr/bin/sh

set -eu

if [ $# -ne 2 ]; then
    echo "usage: $0 C_OUTPUT H_OUTPUT" >&2
    exit 1
fi

c_output=$1
h_output=$2

cat > "$h_output" <<'EOF'
#pragma once
#include <stdint.h>

/* 8-bit input, 16-bit output */
extern const uint16_t srgb_decode_8_to_16_table[256];
static inline uint16_t
srgb_decode_8_to_16(uint8_t v)
{
    return srgb_decode_8_to_16_table[v];
}

/* 8-bit input, 8-bit output */
extern const uint8_t srgb_decode_8_to_8_table[256];

static inline uint8_t
srgb_decode_8_to_8(uint8_t v)
{
    return srgb_decode_8_to_8_table[v];
}
EOF

awk '
BEGIN {
    for (i = 0; i < 256; i++)
        lin[i] = int((i / 255) ^ 2.2 * 65535 + 0.5)
}
END {
    print "#include \"srgb.h\""
    print ""
    print "const uint16_t srgb_decode_8_to_16_table[256] = {"
    for (i = 0; i < 256; i++)
        print "    " lin[i] ","
    print "};"
    print "const uint8_t srgb_decode_8_to_8_table[256] = {"
    for (i = 0; i < 256; i++)
        print "    " int(lin[i] / 256) ","
    print "};"
}
' > "$c_output"
