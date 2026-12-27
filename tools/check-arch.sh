#!/usr/bin/env bash
set -euo pipefail

# Zero-dependency static architecture & hygiene gate for Oronix UsbBridge.
# Enforces (5 gates):
#   1. Package-directory consistency & zero wildcard internal imports (java/ and test/)
#   2. Pure-JVM zero-Android & zero-JUnit boundary on UsbBridgeLogic.java and test/**
#   3. Zero AndroidX, zero AlertDialog/Spinner references
#   4. Manifest hygiene (exact package, versionCode >= 1, minSdk=29/targetSdk=35,
#      zero permissions, android.hardware.usb.host required=false,
#      hardened <application>, <queries> only today.honkai.oronix, PROTOCOL_VERSION=1,
#      all 3 exported components + UsbBridgeAttachActivity default enabled=false)
#   5. USB device filter XML & native CLI wire protocol header hygiene

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

LOGIC_FILE="java/today/honkai/oronix/usb/UsbBridgeLogic.java"

FAILURES=0

pass() {
    printf '  [PASS] %s\n' "$1"
}

fail() {
    printf '  [FAIL] %s\n' "$1" >&2
    FAILURES=$((FAILURES + 1))
}

# Scan Java files after stripping // comments, /* ... */ block comments, and
# string/char literals, printing "file:line:code" for lines matching regex $1.
scan_java_files() {
    local pat="$1"
    shift
    [ "$#" -eq 0 ] && return 0
    PAT="$pat" awk '
    BEGIN { pat = ENVIRON["PAT"] }
    FNR == 1 { in_bc = 0 }
    {
        line = $0
        n = length(line)
        out = ""
        in_str = 0
        in_chr = 0
        i = 1
        while (i <= n) {
            c = substr(line, i, 1)
            c2 = (i < n) ? substr(line, i, 2) : ""
            if (in_bc) {
                if (c2 == "*/") {
                    in_bc = 0
                    i += 2
                } else {
                    i++
                }
            } else if (in_str) {
                if (c == "\\") {
                    i += 2
                } else {
                    if (c == "\"") in_str = 0
                    i++
                }
            } else if (in_chr) {
                if (c == "\\") {
                    i += 2
                } else {
                    if (c == "\047") in_chr = 0
                    i++
                }
            } else if (c2 == "//") {
                break
            } else if (c2 == "/*") {
                in_bc = 1
                i += 2
            } else if (c == "\"") {
                in_str = 1
                out = out " "
                i++
            } else if (c == "\047") {
                in_chr = 1
                out = out " "
                i++
            } else {
                out = out c
                i++
            }
        }
        if (out ~ pat) {
            printf "%s:%d:%s\n", FILENAME, FNR, out
        }
    }' "$@"
}

echo "=== Oronix UsbBridge Architecture & Hygiene Gate ==="

ALL_SRC_FILES=()
if [ -d "java" ]; then
    mapfile -t ALL_SRC_FILES < <(find java -name '*.java' | sort)
fi
ALL_TEST_FILES=()
if [ -d "test" ]; then
    mapfile -t ALL_TEST_FILES < <(find test -name '*.java' | sort)
fi
ALL_JAVA_FILES=("${ALL_SRC_FILES[@]}" "${ALL_TEST_FILES[@]}")

# ---------------------------------------------------------------------------
# 1. Package-directory consistency & zero wildcard internal imports
# ---------------------------------------------------------------------------
c1_err=0
if [ "${#ALL_SRC_FILES[@]}" -eq 0 ]; then
    fail "No Java source files found under java/"
    c1_err=1
else
    matches="$(awk '
        FNR == 1 {
            if (NR > 1 && !found) {
                printf "%s: missing package declaration\n", prev_file
            }
            prev_file = FILENAME
            found = 0
        }
        found { next }
        /^[[:space:]]*package[[:space:]]+[a-zA-Z0-9_.]+[[:space:]]*;/ {
            sub(/^[[:space:]]*package[[:space:]]+/, "")
            sub(/[[:space:]]*;.*$/, "")
            pkg = $0
            found = 1
            dir = FILENAME
            sub(/\/[^\/]+$/, "", dir)
            sub(/^(java|test)\//, "", dir)
            gsub(/\//, ".", dir)
            if (pkg != dir) {
                printf "%s: package '\''%s'\'' does not match directory '\''%s'\''\n", FILENAME, pkg, dir
            }
        }
        END {
            if (NR > 0 && !found) {
                printf "%s: missing package declaration\n", prev_file
            }
        }' "${ALL_JAVA_FILES[@]}")"
    if [ -n "$matches" ]; then
        while IFS= read -r m; do
            fail "$m"
        done <<< "$matches"
        c1_err=1
    fi

    matches="$(scan_java_files '(^|[[:space:];])import[[:space:]]+(static[[:space:]]+)?today\.honkai\.oronix(\.[A-Za-z0-9_]+)*\.\*[[:space:]]*;' "${ALL_JAVA_FILES[@]}")"
    if [ -n "$matches" ]; then
        while IFS= read -r m; do
            fail "$m (wildcard internal import forbidden)"
        done <<< "$matches"
        c1_err=1
    fi
fi
if [ "$c1_err" -eq 0 ]; then
    pass "1. Package-directory consistency & zero wildcard internal imports (${#ALL_SRC_FILES[@]} src, ${#ALL_TEST_FILES[@]} tests)"
fi

# ---------------------------------------------------------------------------
# 2. Pure-JVM zero-Android & zero-JUnit boundary on UsbBridgeLogic.java and test/**
# ---------------------------------------------------------------------------
c2_err=0
PURE_JVM_FILES=()
if [ ! -f "$LOGIC_FILE" ]; then
    fail "Missing pure-JVM logic file: $LOGIC_FILE"
    c2_err=1
else
    PURE_JVM_FILES+=("$LOGIC_FILE")
fi
if [ "${#ALL_TEST_FILES[@]}" -eq 0 ]; then
    fail "No Java test files found under test/"
    c2_err=1
else
    PURE_JVM_FILES+=("${ALL_TEST_FILES[@]}")
fi
if [ "${#PURE_JVM_FILES[@]}" -gt 0 ]; then
    matches="$(scan_java_files '(^|[^A-Za-z0-9_$.])(android\.|org\.junit\.|junit\.)' "${PURE_JVM_FILES[@]}")"
    if [ -n "$matches" ]; then
        while IFS= read -r m; do
            fail "Pure-JVM zero-Android/zero-JUnit violation in $m"
        done <<< "$matches"
        c2_err=1
    fi
fi
if [ "$c2_err" -eq 0 ]; then
    pass "2. Pure-JVM zero-Android & zero-JUnit boundary (${#PURE_JVM_FILES[@]} files: UsbBridgeLogic + test/**)"
fi

# ---------------------------------------------------------------------------
# 3. Zero AndroidX, zero AlertDialog/Spinner references
# ---------------------------------------------------------------------------
c3_err=0
if [ "${#ALL_JAVA_FILES[@]}" -gt 0 ]; then
    matches="$(scan_java_files '(^|[^A-Za-z0-9_$.])(androidx\.|(android\.app\.)?AlertDialog([^A-Za-z0-9_]|$)|(android\.widget\.)?Spinner([^A-Za-z0-9_]|$))' "${ALL_JAVA_FILES[@]}")"
    if [ -n "$matches" ]; then
        while IFS= read -r m; do
            fail "Forbidden AndroidX/legacy widget reference in $m"
        done <<< "$matches"
        c3_err=1
    fi
fi
if [ "$c3_err" -eq 0 ]; then
    pass "3. Zero AndroidX, zero AlertDialog/Spinner references"
fi

# ---------------------------------------------------------------------------
# 4. Manifest hygiene
# ---------------------------------------------------------------------------
c4_err=0
c4_out="$(python3 - <<'PY'
import sys
import xml.etree.ElementTree as ET

ANDROID_NS = "{http://schemas.android.com/apk/res/android}"
EXPECTED_PKG = "today.honkai.oronix.usbbridge"
EXPECTED_HOST_PKG = "today.honkai.oronix"

FORBIDDEN_PERMS = {
    "uses-permission",
    "uses-permission-sdk-23",
    "permission",
    "permission-tree",
    "permission-group",
}
COMPONENT_TAGS = {
    "activity",
    "activity-alias",
    "service",
    "receiver",
    "provider",
}
EXPECTED_COMPONENTS = {
    ("activity", EXPECTED_PKG + ".UsbBridgeSetupActivity"),
    ("service", EXPECTED_PKG + ".UsbBridgeIpcService"),
    ("activity", EXPECTED_PKG + ".UsbBridgeAttachActivity"),
}

errs = []

def resolve_name(pkg, name):
    if not name:
        return ""
    if name.startswith("."):
        return pkg + name
    if "." not in name:
        return pkg + "." + name
    return name

try:
    root = ET.parse("AndroidManifest.xml").getroot()
    if root.tag.split("}", 1)[-1] != "manifest":
        errs.append("AndroidManifest.xml root element must be <manifest>")
    pkg = root.attrib.get("package", "")
    if pkg != EXPECTED_PKG:
        errs.append(f'AndroidManifest.xml package must be "{EXPECTED_PKG}" (got {pkg!r})')

    vc_raw = root.attrib.get(ANDROID_NS + "versionCode", "")
    try:
        vc = int(vc_raw, 10)
    except ValueError:
        vc = -1
    if vc < 1:
        errs.append(f"AndroidManifest.xml android:versionCode must be integer >= 1 (got {vc_raw!r})")

    uses_sdk = root.find("uses-sdk")
    if uses_sdk is None:
        errs.append("AndroidManifest.xml missing <uses-sdk>")
    else:
        min_sdk = uses_sdk.attrib.get(ANDROID_NS + "minSdkVersion")
        target_sdk = uses_sdk.attrib.get(ANDROID_NS + "targetSdkVersion")
        if min_sdk != "29":
            errs.append(f'AndroidManifest.xml minSdkVersion must be "29" (got {min_sdk!r})')
        if target_sdk != "35":
            errs.append(f'AndroidManifest.xml targetSdkVersion must be "35" (got {target_sdk!r})')

    for elem in root.iter():
        local = elem.tag.split("}", 1)[-1]
        if local in FORBIDDEN_PERMS:
            errs.append(f"AndroidManifest.xml must declare ZERO <{local}> elements")

    usb_feature_ok = False
    for feat in root.findall("uses-feature"):
        fname = feat.attrib.get(ANDROID_NS + "name")
        freq = feat.attrib.get(ANDROID_NS + "required")
        if fname == "android.hardware.usb.host":
            if freq != "false":
                errs.append(f'uses-feature android.hardware.usb.host must set android:required="false" (got {freq!r})')
            else:
                usb_feature_ok = True
        else:
            errs.append(f"Unexpected <uses-feature> declared: {fname!r}")
    if not usb_feature_ok:
        errs.append('AndroidManifest.xml missing <uses-feature android:name="android.hardware.usb.host" android:required="false" />')

    queries_nodes = root.findall("queries")
    if len(queries_nodes) != 1:
        errs.append(f"AndroidManifest.xml must have exactly 1 <queries> element (found {len(queries_nodes)})")
    else:
        q_pkgs = []
        for ch in list(queries_nodes[0]):
            ch_tag = ch.tag.split("}", 1)[-1]
            if ch_tag != "package":
                errs.append(f"AndroidManifest.xml <queries> must only contain <package>, found <{ch_tag}>")
            else:
                q_pkgs.append(ch.attrib.get(ANDROID_NS + "name"))
        if q_pkgs != [EXPECTED_HOST_PKG]:
            errs.append(f'AndroidManifest.xml <queries> must only query "{EXPECTED_HOST_PKG}" (got {q_pkgs!r})')

    app = root.find("application")
    if app is None:
        errs.append("AndroidManifest.xml missing <application>")
    else:
        required_app_attrs = {
            "allowBackup": "false",
            "fullBackupContent": "false",
            "extractNativeLibs": "false",
            "usesCleartextTraffic": "false",
        }
        for attr, expected in required_app_attrs.items():
            actual = app.attrib.get(ANDROID_NS + attr)
            if actual != expected:
                errs.append(f'AndroidManifest.xml <application> must set android:{attr}="{expected}" (got {actual!r})')

        meta = {}
        for md in app.findall("meta-data"):
            name = md.attrib.get(ANDROID_NS + "name")
            val = md.attrib.get(ANDROID_NS + "value")
            if name:
                meta[name] = val

        proto_key = EXPECTED_PKG + ".PROTOCOL_VERSION"
        if meta.get(proto_key) != "1":
            errs.append(f'AndroidManifest.xml <meta-data> {proto_key} must be "1" (got {meta.get(proto_key)!r})')

        if ANDROID_NS + "name" in app.attrib:
            errs.append(f"AndroidManifest.xml <application> must not declare unexpected android:name ({app.attrib.get(ANDROID_NS + 'name')!r})")

        found_components = set()
        for ch in list(app):
            tag = ch.tag.split("}", 1)[-1]
            if tag not in COMPONENT_TAGS:
                continue
            fqcn = resolve_name(pkg, ch.attrib.get(ANDROID_NS + "name", ""))
            comp_key = (tag, fqcn)
            if comp_key in found_components:
                errs.append(f"AndroidManifest.xml declares duplicate component: {comp_key}")
            found_components.add(comp_key)
            exported = ch.attrib.get(ANDROID_NS + "exported")
            if exported != "true":
                errs.append(f'{fqcn} must set android:exported="true" (got {exported!r})')
            if comp_key == ("activity", EXPECTED_PKG + ".UsbBridgeAttachActivity"):
                if ch.attrib.get(ANDROID_NS + "enabled") != "false":
                    errs.append(f'UsbBridgeAttachActivity must set android:enabled="false" by default (got {ch.attrib.get(ANDROID_NS + "enabled")!r})')
                if ch.attrib.get(ANDROID_NS + "excludeFromRecents") != "true":
                    errs.append('UsbBridgeAttachActivity must set android:excludeFromRecents="true"')
                if ch.attrib.get(ANDROID_NS + "noHistory") != "true":
                    errs.append('UsbBridgeAttachActivity must set android:noHistory="true"')
                usb_res = None
                for smd in ch.findall("meta-data"):
                    if smd.attrib.get(ANDROID_NS + "name") == "android.hardware.usb.action.USB_DEVICE_ATTACHED":
                        usb_res = smd.attrib.get(ANDROID_NS + "resource")
                if usb_res != "@xml/usb_device_filter":
                    errs.append(f'UsbBridgeAttachActivity meta-data USB_DEVICE_ATTACHED must reference "@xml/usb_device_filter" (got {usb_res!r})')

        missing = sorted(EXPECTED_COMPONENTS - found_components)
        extra = sorted(found_components - EXPECTED_COMPONENTS)
        if missing:
            errs.append(f"AndroidManifest.xml missing expected components: {missing}")
        if extra:
            errs.append(f"AndroidManifest.xml declares unexpected components: {extra}")
except Exception as e:
    errs.append(f"Failed to parse AndroidManifest.xml: {e}")

for err in errs:
    print(err)
sys.exit(1 if errs else 0)
PY
)" || c4_err=1
if [ -n "$c4_out" ]; then
    while IFS= read -r m; do
        fail "$m"
    done <<< "$c4_out"
fi
if [ "$c4_err" -eq 0 ]; then
    pass "4. Manifest hygiene (0 permissions, usb.host required=false, hardened <application>, PROTOCOL_VERSION=1, UsbBridgeAttachActivity default disabled)"
fi

# ---------------------------------------------------------------------------
# 5. USB device filter XML & CLI protocol header hygiene
# ---------------------------------------------------------------------------
c5_err=0
c5_out="$(python3 - <<'PY'
import sys
import xml.etree.ElementTree as ET

errs = []
try:
    root = ET.parse("res/xml/usb_device_filter.xml").getroot()
    if root.tag.split("}", 1)[-1] != "resources":
        errs.append("res/xml/usb_device_filter.xml root element must be <resources>")
    devs = [ch for ch in list(root) if ch.tag.split("}", 1)[-1] == "usb-device"]
    if len(devs) < 1:
        errs.append("res/xml/usb_device_filter.xml must declare at least one <usb-device />")
except Exception as e:
    errs.append(f"Failed to parse res/xml/usb_device_filter.xml: {e}")

try:
    with open("cli/jx_vusb_proto.h", "r", encoding="utf-8") as fh:
        hdr = fh.read()
    for token in ("0x55534231U", "VUSB_PROTO_VER", "VUSB_OP_OPEN", "VUSB_OP_LIST", "VUSB_OP_REQ_PERM", "VUSB_OP_STATUS", "VUSB_OP_SUBSCRIBE_UEVENT", "VUSB_MAX_UEVENT_LEN", "VUSB_DEFAULT_GUEST_SOCK"):
        if token not in hdr:
            errs.append(f"cli/jx_vusb_proto.h missing expected symbol: {token}")
except Exception as e:
    errs.append(f"Failed to read cli/jx_vusb_proto.h: {e}")

try:
    with open("cli/jx_vtty_proto.h", "r", encoding="utf-8") as fh:
        vhdr = fh.read()
    for token in ("0x54545931U", "VTTY_PROTO_VER", "VTTY_GUEST_DIR", "VTTY_CMD_FLOCK", "vtty_open_ack", "vtty_ctl_req", "vtty_ctl_resp"):
        if token not in vhdr:
            errs.append(f"cli/jx_vtty_proto.h missing expected symbol: {token}")
except Exception as e:
    errs.append(f"Failed to read cli/jx_vtty_proto.h: {e}")

for err in errs:
    print(err)
sys.exit(1 if errs else 0)
PY
)" || c5_err=1
if [ -n "$c5_out" ]; then
    while IFS= read -r m; do
        fail "$m"
    done <<< "$c5_out"
fi
if [ "$c5_err" -eq 0 ]; then
    pass "5. USB device filter XML & CLI wire protocol header hygiene"
fi

if [ "$FAILURES" -gt 0 ]; then
    printf '=== Architecture gate FAILED (%d violation(s)) ===\n' "$FAILURES" >&2
    exit 1
fi
echo "=== Architecture gate PASSED ==="
