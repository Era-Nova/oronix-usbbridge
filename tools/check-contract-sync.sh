#!/usr/bin/env bash
set -euo pipefail

# Verify the 4 vendored UsbBridge contract files stay byte-for-byte synced
# with the upstream Oronix host repository (wmdroid).
# Usage: tools/check-contract-sync.sh [WMDROID_DIR]

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

WMDROID_DIR="${1:-${WMDROID_DIR:-../../wmdroid}}"

if [ ! -d "$WMDROID_DIR" ]; then
    echo "ERROR: wmdroid directory not found: $WMDROID_DIR (pass path as arg or set WMDROID_DIR=...)" >&2
    exit 1
fi

CONTRACT_FILES=(
    "today/honkai/oronix/core/CompanionPackageVerifier.java"
    "today/honkai/oronix/usb/UsbBridgeLogic.java"
    "today/honkai/oronix/usb/UsbBridgeProtocol.java"
    "today/honkai/oronix/usb/UsbBridgeVerifier.java"
)

echo "=== Oronix UsbBridge Contract Sync Check (vs $WMDROID_DIR) ==="
DRIFTED=0

for rel in "${CONTRACT_FILES[@]}"; do
    local_file="java/$rel"
    upstream_file="$WMDROID_DIR/app/java/$rel"

    if [ ! -f "$local_file" ]; then
        echo "  [FAIL] Missing local contract file: $local_file" >&2
        DRIFTED=$((DRIFTED + 1))
        continue
    fi
    if [ ! -f "$upstream_file" ]; then
        echo "  [FAIL] Missing upstream contract file: $upstream_file" >&2
        DRIFTED=$((DRIFTED + 1))
        continue
    fi

    if diff -u "$upstream_file" "$local_file"; then
        echo "  [PASS] $rel"
    else
        echo "  [FAIL] Contract drift detected in $rel" >&2
        DRIFTED=$((DRIFTED + 1))
    fi
done

PROTO_HEADERS=(
    "jx_vusb_proto.h"
    "jx_vtty_proto.h"
)

for hdr in "${PROTO_HEADERS[@]}"; do
    local_hdr="cli/$hdr"
    upstream_hdr="$WMDROID_DIR/janux/include/$hdr"
    if [ -f "$local_hdr" ] && [ -f "$upstream_hdr" ]; then
        if diff -u "$upstream_hdr" "$local_hdr"; then
            echo "  [PASS] $local_hdr == janux/include/$hdr"
        else
            echo "  [FAIL] Native protocol header drift detected in $local_hdr" >&2
            DRIFTED=$((DRIFTED + 1))
        fi
    else
        echo "  [FAIL] Missing $hdr on one or both sides" >&2
        DRIFTED=$((DRIFTED + 1))
    fi
done

if [ "$DRIFTED" -gt 0 ]; then
    echo "=== Contract sync FAILED ($DRIFTED file(s) drifted or missing) ===" >&2
    exit 1
fi
echo "=== Contract sync PASSED (${#CONTRACT_FILES[@]} Java + ${#PROTO_HEADERS[@]} C headers identical) ==="
