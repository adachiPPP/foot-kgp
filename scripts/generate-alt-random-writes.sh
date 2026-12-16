#!/usr/bin/sh

set -eu

usage() {
    echo "usage: $0 [--rows=N] [--cols=N] [--colors-regular] [--colors-bright]" \
         "[--colors-256] [--colors-rgb] [--scroll] [--scroll-region]" \
         "[--attr-bold] [--attr-italic] [--attr-underline] [--sixel]" \
         "[--seed=N] [OUT]" >&2
    exit 1
}

rows=""
cols=""
colors_regular=0
colors_bright=0
colors_256=0
colors_rgb=0
scroll=0
scroll_region=0
attr_bold=0
attr_italic=0
attr_underline=0
sixel=0
seed=""
out=""

while [ $# -gt 0 ]; do
    case $1 in
        --rows=*) rows=${1#*=} ;;
        --cols=*) cols=${1#*=} ;;
        --colors-regular) colors_regular=1 ;;
        --colors-bright) colors_bright=1 ;;
        --colors-256) colors_256=1 ;;
        --colors-rgb) colors_rgb=1 ;;
        --scroll) scroll=1 ;;
        --scroll-region) scroll_region=1 ;;
        --attr-bold) attr_bold=1 ;;
        --attr-italic) attr_italic=1 ;;
        --attr-underline) attr_underline=1 ;;
        --sixel) sixel=1 ;;
        --seed=*) seed=${1#*=} ;;
        -h|--help) usage ;;
        --*) echo "unknown option: $1" >&2; usage ;;
        *) out=$1 ;;
    esac
    shift
done

if [ -z "$rows" ] || [ -z "$cols" ]; then
    size=$(stty size < /dev/tty 2>/dev/null) || size=""
    if [ -n "$size" ]; then
        [ -n "$rows" ] || rows=${size% *}
        [ -n "$cols" ] || cols=${size#* }
    fi
fi

if [ -z "$rows" ] || [ -z "$cols" ]; then
    echo "could not get terminal width/height; use --rows and --cols" >&2
    exit 1
fi

if [ "$rows" -le 0 ] || [ "$cols" -le 0 ]; then
    echo "invalid terminal size: ${rows}x${cols}" >&2
    exit 1
fi

height=$((rows * 15))
width=$((cols * 8))

if [ -n "$out" ]; then
    exec > "$out"
fi

LC_ALL=C awk \
    -v rows="$rows" -v cols="$cols" -v width="$width" -v height="$height" \
    -v colors_regular="$colors_regular" -v colors_bright="$colors_bright" \
    -v colors_256="$colors_256" -v colors_rgb="$colors_rgb" \
    -v scroll="$scroll" -v scroll_region="$scroll_region" \
    -v attr_bold="$attr_bold" -v attr_italic="$attr_italic" \
    -v attr_underline="$attr_underline" -v sixel="$sixel" -v seed="$seed" '
function rnd(n) {
    return int(rand() * n)
}

function choice(arr, n) {
    return arr[rnd(n) + 1]
}

function repeat(s, n,   out, i) {
    out = ""
    for (i = 0; i < n; i++)
        out = out s
    return out
}

BEGIN {
    if (seed != "")
        srand(seed)
    else
        srand()

    n_alphabet = 0
    ascii = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRTSTUVWXYZ0123456789 "
    for (i = 1; i <= length(ascii); i++)
        alphabet[++n_alphabet] = substr(ascii, i, 1)
    alphabet[++n_alphabet] = "ö"
    alphabet[++n_alphabet] = "ä"
    alphabet[++n_alphabet] = "å"
    alphabet[++n_alphabet] = " "
    alphabet[++n_alphabet] = "👨"
    alphabet[++n_alphabet] = "👩"
    alphabet[++n_alphabet] = "🧒"
    alphabet[++n_alphabet] = "👩🏽‍🔬"
    alphabet[++n_alphabet] = "🇸🇪"

    n_variants = 0
    variant[++n_variants] = 0
    if (colors_regular)
        variant[++n_variants] = 1
    if (colors_bright)
        variant[++n_variants] = 2
    if (colors_256)
        variant[++n_variants] = 3
    if (colors_rgb)
        variant[++n_variants] = 4

    count = 256 * 1024

    printf "\033[?1049h"

    for (i = 0; i < count; i++) {
        if (scroll && rnd(256) == 0) {
            printf "\033[m"

            if (scroll_region && rnd(256) == 0) {
                top = rnd(3)
                bottom = rnd(3)
                printf "\033[%d;%dr", top, rows - bottom
            }

            lines_to_scroll = rnd(rows - 1)
            rev = rnd(2)
            if (!rev && rnd(2)) {
                printf "\033[%d;%dH", rows, cols
                for (j = 0; j < lines_to_scroll; j++)
                    printf "\n"
            } else {
                printf "\033[%d%s", lines_to_scroll + 1, (rev == 1 ? "T" : "S")
            }
            continue
        }

        row = rnd(rows)
        col = rnd(cols)
        c = choice(alphabet, n_alphabet)

        repeat_count = rnd((cols - col) + 1)

        v = choice(variant, n_variants)

        printf "\033[%d;%dH", row + 1, col + 1

        if (v == 1 || v == 2) {
            do_bg = rnd(2)
            base = do_bg ? 40 : 30
            if (v == 2)
                base += 60

            idx = rnd(8)
            printf "\033[%dm", base + idx
        } else if (v == 3) {
            do_bg = rnd(2)
            base = do_bg ? 48 : 38

            idx = rnd(256)
            if (rnd(2))
                printf "\033[%d;5;%dm", base, idx
            else
                printf "\033[%d:5:%dm", base, idx
        } else if (v == 4) {
            do_bg = rnd(2)
            base = do_bg ? 48 : 38

            r = rnd(256)
            g = rnd(256)
            b = rnd(256)

            if (rnd(2))
                printf "\033[%d;2;%d;%d;%dm", base, r, g, b
            else
                printf "\033[%d:2::%d:%d:%dm", base, r, g, b
        }

        if (attr_bold && rnd(5) == 0)
            printf "\033[1m"
        if (attr_italic && rnd(5) == 0)
            printf "\033[3m"
        if (attr_underline && rnd(5) == 0)
            printf "\033[4m"

        printf "%s", repeat(c, repeat_count)

        if (rnd(2)) {
            n_resets = 0
            reset[++n_resets] = "\033[m"
            reset[++n_resets] = "\033[39m"
            reset[++n_resets] = "\033[49m"
            printf "%s", choice(reset, n_resets)
        }
    }

    printf "\033[m\033[r"

    if (sixel) {
        sixels = "?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"

        last_pos_set = 0

        for (i = 0; i < 20; i++) {
            if (last_pos_set && rnd(2)) {
                # reuse the previous sixel position and size
            } else {
                last_pos_row = rnd(int(rows / 2)) + 1
                last_pos_col = rnd(int(cols / 2)) + 1
                last_size_h = rnd(int((height + 1) / 2))
                last_size_w = rnd(int((width + 1) / 2))
                last_pos_set = 1
            }

            printf "\033[%d;%dH", last_pos_row, last_pos_col
            six_height = last_size_h
            six_width = last_size_w
            six_rows = int((six_height + 5) / 6)

            sixel_p2 = rnd(2)
            printf "\033P;%dq", sixel_p2

            printf "\"1;1;%d;%d", six_width, six_height

            for (idx = 0; idx < 256; idx++) {
                printf "#%d;2;%d;%d;%d", idx, rnd(101), rnd(101), rnd(101)
            }

            for (row = 0; row < six_rows; row++) {
                band_count = rnd(29) + 4
                for (band = 0; band < band_count; band++) {
                    printf "#%d", rnd(256)

                    if (rnd(2)) {
                        for (col = 0; col < six_width; col++)
                            printf "%s", substr(sixels, rnd(length(sixels)) + 1, 1)
                    } else {
                        pix_left = six_width
                        while (pix_left > 0) {
                            repeat_count = rnd(pix_left) + 1
                            printf "!%d%s", repeat_count, substr(sixels, rnd(length(sixels)) + 1, 1)
                            pix_left -= repeat_count
                        }
                    }

                    if (band + 1 < band_count)
                        printf "$"
                    else if (row + 1 < six_rows)
                        printf "-"
                }
            }

            printf "\033\\"
        }
    }

    printf "\033[?1049l"
}
'
