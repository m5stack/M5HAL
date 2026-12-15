#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../../.." && pwd)"

file_list="$(mktemp "${TMPDIR:-/tmp}/m5hal-resource-domain-files.XXXXXX")"
root_list="$(mktemp "${TMPDIR:-/tmp}/m5hal-resource-domain-root.XXXXXX")"
trap 'rm -f "$file_list" "$root_list"' EXIT

fixed_file="$REPO/src/m5_hal/v2/core.cpp"
if [ ! -f "$fixed_file" ]; then
    echo "resource-domain global fence: required file is missing: $fixed_file" >&2
    exit 1
fi
printf '%s\0' "$fixed_file" > "$file_list"

for root in "$REPO/src/lhal/v2/variants" "$REPO/src/lhal/v2/hal" "$REPO/impl/lhal/v2/variants" "$REPO/impl/lhal/v2/hal"; do
    if [ ! -d "$root" ]; then
        echo "resource-domain global fence: required scan root is missing: $root" >&2
        exit 1
    fi
    if ! find "$root" -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.inl' \) \
        -print0 > "$root_list"; then
        echo "resource-domain global fence: failed to enumerate scan root: $root" >&2
        exit 1
    fi
    if [ ! -s "$root_list" ]; then
        echo "resource-domain global fence: scan root has no matching source files: $root" >&2
        exit 1
    fi
    cat "$root_list" >> "$file_list"
done

failed=0
while IFS= read -r -d '' file; do
    # Strip comments so public documentation examples do not mask the
    # production invariant. Scan the entire v2 implementation, including the
    # files that own the default facade; allow only the exact public singleton
    # declarations/definitions and the two centralized compatibility seams.
    relative=${file#"$REPO/"}
    allowed='a^'
    expected=0
    case "$relative" in
        src/m5_hal/v2/core.cpp)
            # defaultAllocator() lives here next to the ESP-IDF Temp fallback
            # (DMA-capable internal RAM) so the default domain and its heap
            # hooks are defined in one translation unit.
            allowed='^[[:space:]]*(static const LocalResourceContext resources = getDefaultHal\(\)\.resourceDomain\(\)\.localResources\(\);|Hal& DefaultHal = getDefaultHal\(\);|Hal& M5_Hal[[:space:]]+= getDefaultHal\(\);|return getDefaultHal\(\)\.Memory;|auto r = lhal::v2::DefaultHal\.(begin|end)\(\);)[[:space:]]*$'
            expected=6
            ;;
        src/lhal/v2/hal/hal_core.hpp)
            allowed='^[[:space:]]*(friend Hal& getDefaultHal\(\);|inline Hal& getDefaultHal\(\)|extern Hal& DefaultHal;)[[:space:]]*$'
            expected=3
            ;;
        impl/lhal/v2/hal/remote/server_bus_pool.inl)
            # ServerPhysicalBusPool defaults to the process Hal when no target
            # Hal is injected (tests and multi-domain servers pass one).
            allowed='^[[:space:]]*ServerPhysicalBusPool::ServerPhysicalBusPool\(Hal\* target\) : hal\{target \? \*target : getDefaultHal\(\)\}[[:space:]]*$'
            expected=1
            ;;
    esac

    if ! stripped=$(perl -0777 -pe 's{//.*?$}{}gm; s{/\*.*?\*/}{}gs' "$file"); then
        echo "resource-domain global fence: failed to read source file: $file" >&2
        failed=1
        continue
    fi
    hits=$(printf '%s\n' "$stripped" | grep -E '\b(M5_Hal|getM5_Hal|DefaultHal|getDefaultHal)\b' || true)
    actual=$(printf '%s\n' "$hits" | awk 'NF { ++count } END { print count + 0 }')
    unexpected=$(printf '%s\n' "$hits" | grep -Ev "^[[:space:]]*$|$allowed" || true)
    if [ "$actual" -ne "$expected" ] || [ -n "$unexpected" ]; then
        echo "resource-domain global fence: unexpected default Hal reference: $file" >&2
        if [ -n "$unexpected" ]; then
            printf '%s\n' "$unexpected" >&2
        fi
        echo "resource-domain global fence: expected $expected allowed occurrence(s), found $actual" >&2
        failed=1
    fi
done < "$file_list"

if [ "$failed" -ne 0 ]; then
    exit 1
fi
echo "resource-domain global fence: PASS"
