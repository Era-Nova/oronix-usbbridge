#!/usr/bin/env sh
# Sign a zipaligned APK using:
#   explicit KEYSTORE / KEYSTORE_PROPERTIES
#   -> ./keystore.properties
#   -> ../../wmdroid/keystore.properties
#   -> ../wmdroid/keystore.properties
#   -> auto-generated ~/.android/debug.keystore
# Usage: tools/sign-apk.sh <aligned-apk> <output-apk>
set -eu

if [ "$#" -ne 2 ]; then
    echo "Usage: $0 <aligned-apk> <output-apk>" >&2
    exit 2
fi

in_apk="$1"
out_apk="$2"

: "${BUILD_TOOLS:?ERROR: BUILD_TOOLS is not set}"
java_home="${JAVA_HOME:-}"
props="${KEYSTORE_PROPERTIES:-}"
ks="${KEYSTORE:-}"
alias="${KEY_ALIAS:-}"
sp="${KEYSTORE_PASS:-}"
kp="${KEY_PASS:-}"

if [ -n "$props" ] && [ ! -f "$props" ]; then
    echo "ERROR: KEYSTORE_PROPERTIES not found: $props" >&2
    exit 1
fi
if [ -z "$ks" ] && [ -z "$props" ]; then
    if [ -f keystore.properties ]; then
        props="keystore.properties"
    elif [ -f ../../wmdroid/keystore.properties ]; then
        props="../../wmdroid/keystore.properties"
    elif [ -f ../wmdroid/keystore.properties ]; then
        props="../wmdroid/keystore.properties"
    fi
fi

if [ -z "$ks" ] && [ -n "$props" ]; then
    cr="$(printf '\r')"
    while IFS='=' read -r k v || [ -n "$k" ]; do
        v="${v%$cr}"
        case "$k" in
            storeFile) ks="$v" ;;
            keyAlias) alias="$v" ;;
            storePassword) sp="$v" ;;
            keyPassword) kp="$v" ;;
        esac
    done < "$props"
    case "$ks" in
        /*) ;;
        "") ;;
        *)
            props_dir="$(dirname "$props")"
            real_props=""
            if [ -L "$props" ]; then
                real_props="$(readlink -f "$props" 2>/dev/null || python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$props" 2>/dev/null || true)"
            fi
            if [ -n "$real_props" ] && [ -f "$(dirname "$real_props")/$ks" ]; then
                ks="$(dirname "$real_props")/$ks"
            elif [ -f "$props_dir/$ks" ]; then
                ks="$props_dir/$ks"
            elif [ -n "$real_props" ]; then
                ks="$(dirname "$real_props")/$ks"
            else
                ks="$props_dir/$ks"
            fi
            ;;
    esac
    if [ -z "$ks" ] || [ -z "$alias" ] || [ -z "$sp" ] || [ ! -f "$ks" ]; then
        echo "ERROR: invalid KEYSTORE_PROPERTIES or missing storeFile in $props" >&2
        exit 1
    fi
elif [ -n "$ks" ]; then
    if [ ! -f "$ks" ]; then
        echo "ERROR: KEYSTORE not found: $ks" >&2
        exit 1
    fi
    : "${alias:=androiddebugkey}"
    : "${sp:=android}"
else
    ks="$HOME/.android/debug.keystore"
    alias="androiddebugkey"
    sp="android"
    if [ ! -f "$ks" ]; then
        mkdir -p "$(dirname "$ks")"
        keytool_bin="keytool"
        if [ -n "$java_home" ]; then
            keytool_bin="$java_home/bin/keytool"
        fi
        "$keytool_bin" -genkeypair -v -keystore "$ks" -storepass android \
            -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
            -dname "CN=Android Debug,O=Android,C=US"
    fi
fi

: "${kp:=$sp}"
echo "Signing APK with $(basename "$ks") (alias=$alias)"

if [ -n "$java_home" ]; then
    PATH="$java_home/bin:$PATH"
fi
export PATH

KEYSTORE_PASS="$sp" KEY_PASS="$kp" \
    "$BUILD_TOOLS/apksigner" sign \
    --ks "$ks" --ks-key-alias "$alias" \
    --ks-pass env:KEYSTORE_PASS --key-pass env:KEY_PASS \
    --out "$out_apk" "$in_apk"
