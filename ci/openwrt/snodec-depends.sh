#!/bin/bash
set -euo pipefail
export LC_ALL=C

# Keep SDK ABI suffixes.
# A link target that supplied only headers must not become a runtime pin.
{
    printf '%s\n' "$4" | tr ',' '\n' | awk '$1 !~ /^snodec-/ {print $1}'
    find "$2/usr" -type f \( -path '*/usr/bin/*' -o -name '*.so.*' \) -exec "$1" -d {} + |
        sed -n 's/.*(NEEDED).*\[lib\(snodec-[^.]\+\)\.so\..*\]/\1/p'
} | sort -u | awk -v version="$3" '
    NF {
        printf "%s%s", sep, $1
        if (version && $1 ~ /^snodec-/) {
            printf " (=%s)", version
        }
        sep = ", "
    }
    END { print "" }'
