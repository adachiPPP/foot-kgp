#!/usr/bin/sh

set -eu

if [ $# -ne 4 ]; then
    echo "usage: $0 SOURCE_ENTRY_NAME SOURCE TARGET_ENTRY_NAME TARGET" >&2
    exit 1
fi

source_entry_name=$1
source=$2
target_entry_name=$3
target=$4

LC_ALL=C awk -v source_entry_name="$source_entry_name" \
               -v target_entry_name="$target_entry_name" '
function ascii() {
    if (ascii_table == "")
        for (i = 1; i < 128; i++)
            ascii_table = ascii_table sprintf("%c", i)
    return ascii_table
}

function ord(c) {
    return index(ascii(), c) - 1
}

function transform(value,   out, out2, i, c, nxt, ctrl_set, pos) {
    ctrl_set = "@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_?"

    out = ""
    i = 1
    while (i <= length(value)) {
        c = substr(value, i, 1)
        if (c == "^" && i < length(value)) {
            nxt = substr(value, i + 1, 1)
            pos = index(ctrl_set, nxt)
            if (pos > 0) {
                if (nxt == "?")
                    out = out "\\x7f"
                else
                    out = out sprintf("\\x%02x", pos - 1)
                i += 2
                continue
            }
        }
        out = out c
        i++
    }

    out2 = ""
    i = 1
    while (i <= length(out)) {
        c = substr(out, i, 1)
        if (c == "\\" && i < length(out)) {
            nxt = substr(out, i + 1, 1)
            if (nxt == "E" || nxt == "e") {
                if (i + 1 < length(out) && substr(out, i + 2, 1) ~ /[0-7]/) {
                    out2 = out2 "\\033\" \"" substr(out, i + 2, 1)
                    i += 3
                    continue
                }
                out2 = out2 "\\033"
                i += 2
                continue
            } else if (nxt == "," || nxt == ":" || nxt == "^") {
                out2 = out2 nxt
                i += 2
                continue
            }
        }
        out2 = out2 c
        i++
    }

    gsub(/\\s/, " ", out2)

    if (out2 ~ /\\l/) {
        print "\\l escape sequence" > "/dev/stderr"
        exit 1
    }

    return out2
}

function find_fragment(name) {
    if (!(name in fragment_index)) {
        print "unknown fragment: " name > "/dev/stderr"
        exit 1
    }
    return fragment_index[name]
}

function add_capability(frag, name, type, value) {
    if ((frag SUBSEP name) in cap_index) {
        print "duplicate capability: " name > "/dev/stderr"
        exit 1
    }

    n_caps[frag]++
    cap_name[frag, n_caps[frag]] = name
    cap_type[frag, n_caps[frag]] = type
    cap_value[frag, n_caps[frag]] = value
    cap_index[frag, name] = n_caps[frag]
}

function del_capability(frag, name,   j) {
    j = cap_index[frag, name]
    cap_name[frag, j] = ""
    delete cap_index[frag, name]
}

{
    line = $0
    sub(/^[[:space:]]+/, "", line)
    sub(/[[:space:]]+$/, "", line)
    if (substr(line, 1, 1) == "#")
        next
    all = all line
}

END {
    pos = 1
    while (pos <= length(all)) {
        rest = substr(all, pos)

        if (match(rest, /^[-+A-Za-z0-9_@]+\|/)) {
            name = substr(rest, 1, RLENGTH - 1)
            comma = index(rest, ",")
            if (comma == 0) {
                print "malformed entry: " name > "/dev/stderr"
                exit 1
            }
            desc = substr(rest, RLENGTH + 1, comma - RLENGTH - 1)

            if (name in fragment_index) {
                print "duplicate fragment: " name > "/dev/stderr"
                exit 1
            }

            n_fragments++
            fragment_name[n_fragments] = name
            fragment_desc[n_fragments] = desc
            fragment_index[name] = n_fragments
            n_caps[n_fragments] = 0
            cur = n_fragments

            pos += comma
        } else if (match(rest, /^[A-Za-z0-9_]+,/)) {
            name = substr(rest, 1, RLENGTH - 1)
            add_capability(cur, name, "bool", "")
            pos += RLENGTH
        } else if (match(rest, /^[A-Za-z0-9_]+#(0x)?[0-9a-fA-F]+,/)) {
            token = substr(rest, 1, RLENGTH - 1)
            hash = index(token, "#")
            name = substr(token, 1, hash - 1)
            raw = substr(token, hash + 1)
            if (substr(raw, 1, 2) == "0x")
                value = hex2dec(substr(raw, 3))
            else
                value = raw + 0
            add_capability(cur, name, "int", value)
            pos += RLENGTH
        } else if (match(rest, /^[A-Za-z0-9_]+=/)) {
            name = substr(rest, 1, RLENGTH - 1)
            rest2 = substr(rest, RLENGTH + 1)
            comma = index(rest2, ",")
            if (comma == 0) {
                print "malformed string capability: " name > "/dev/stderr"
                exit 1
            }
            value = transform(substr(rest2, 1, comma - 1))
            add_capability(cur, name, "str", value)
            pos += RLENGTH + comma
        } else {
            print "failed to parse: " substr(rest, 1, 40) > "/dev/stderr"
            exit 1
        }
    }

    for (f = 1; f <= n_fragments; f++) {
        if (!((f SUBSEP "use") in cap_index))
            continue

        j = cap_index[f, "use"]
        used = find_fragment(cap_value[f, j])

        for (k = 1; k <= n_caps[used]; k++) {
            if (cap_name[used, k] == "")
                continue
            add_capability(f, cap_name[used, k], cap_type[used, k], cap_value[used, k])
        }

        del_capability(f, "use")
    }

    entry = find_fragment(source_entry_name)

    if ((entry SUBSEP "RGB") in cap_index)
        del_capability(entry, "RGB")
    add_capability(entry, "Co", "int", 256)
    add_capability(entry, "TN", "str", target_entry_name)
    add_capability(entry, "name", "str", target_entry_name)
    add_capability(entry, "RGB", "int", 8)
    add_capability(entry, "query-os-name", "str", "Linux")

    n = 0
    for (k = 1; k <= n_caps[entry]; k++) {
        if (cap_name[entry, k] != "")
            sorted[++n] = cap_name[entry, k]
    }
    for (i = 2; i <= n; i++) {
        v = sorted[i]
        j = i - 1
        while (j >= 1 && sorted[j] > v) {
            sorted[j + 1] = sorted[j]
            j--
        }
        sorted[j + 1] = v
    }

    parts = ""
    n_parts = 0
    for (i = 1; i <= n; i++) {
        name = sorted[i]
        k = cap_index[entry, name]
        if (cap_type[entry, k] == "bool")
            value = ""
        else if (cap_type[entry, k] == "int")
            value = sprintf("%d", cap_value[entry, k])
        else
            value = cap_value[entry, k]

        part[++n_parts] = name
        part[++n_parts] = value
    }

    printf "#pragma once\n"
    printf "\n"
    printf "static const char terminfo_capabilities[] = \""
    for (i = 1; i <= n_parts; i++) {
        if (i > 1)
            printf "\\0\" \""
        printf "%s", part[i]
    }
    printf "\";\n"
}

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
' "$source" > "$target"
