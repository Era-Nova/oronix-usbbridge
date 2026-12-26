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

if [ -f "cli/jx_vusb_proto.h" ] && [ -f "$WMDROID_DIR/janux/include/jx_vusb_proto.h" ]; then
    if diff -u "$WMDROID_DIR/janux/include/jx_vusb_proto.h" "cli/jx_vusb_proto.h"; then
        echo "  [PASS] cli/jx_vusb_proto.h == janux/include/jx_vusb_proto.h"
    else
        echo "  [FAIL] Native protocol header drift detected in cli/jx_vusb_proto.h" >&2
        DRIFTED=$((DRIFTED + 1))
    fi
else
    echo "  [FAIL] Missing jx_vusb_proto.h on one or both sides" >&2
    DRIFTED=$((DRIFTED + 1))
fi

if [ "$DRIFTED" -gt 0 ]; then
    echo "=== Contract sync FAILED ($DRIFTED file(s) drifted or missing) ===" >&2
    exit 1
fi
echo "=== Contract sync PASSED (${#CONTRACT_FILES[@]} Java + 1 C header identical) ==="
