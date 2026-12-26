#!/usr/bin/env python3
"""Pure Python 3 stdlib release-manifest.json generator for Oronix UsbBridge.

Implements frozen decentralized release-meta schema v1:
  - Reads AndroidManifest.xml (package, versionCode, versionName, PROTOCOL_VERSION)
  - Computes SHA-256 and sizeBytes of the signed release APK
  - Writes UTF-8 release-manifest.json (<= 32 KiB)
  - Supports anti-downgrade check (--check-downgrade-against, exit 0 or 10)
  - Supports printing the legacy updates-v1.json snippet (--print-updates-snippet)
"""

import argparse
import datetime
import hashlib
import json
import os
import re
import sys
import tempfile
import urllib.parse
import xml.etree.ElementTree as ET

SCHEMA_VERSION = 1
COMPONENT_ID = "usbbridge"
EXPECTED_PACKAGE_NAME = "today.honkai.oronix.usbbridge"
PROTOCOL_VERSION_META_NAME = "today.honkai.oronix.usbbridge.PROTOCOL_VERSION"
DEFAULT_REPO_URL = "https://github.com/Era-Nova/oronix-usbbridge"
DEFAULT_ANDROID_MANIFEST = "AndroidManifest.xml"
DEFAULT_OUTPUT = "build/release-manifest.json"
DEFAULT_MIN_HOST_VERSION_CODE = 28

MAX_APK_BYTES = 64 * 1024 * 1024  # 64 MiB
MAX_SINGLE_MANIFEST_BYTES = 32 * 1024  # 32 KiB
MAX_SUMMARY_CHARS = 512

EXIT_OK = 0
EXIT_ERROR = 1
EXIT_DOWNGRADE = 10

ANDROID_NS = "{http://schemas.android.com/apk/res/android}"
ALLOWED_REPO_URL_PREFIXES = (
    "https://github.com/era-nova/",
    "https://github.com/qrzbing/",
)
ALLOWED_OFFICIAL_URL_PREFIXES = (
    "https://github.com/era-nova/",
    "https://raw.githubusercontent.com/era-nova/",
    "https://github.com/qrzbing/",
    "https://raw.githubusercontent.com/qrzbing/",
)
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
DIGITS_RE = re.compile(r"^[0-9]+$")
TAG_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
BASENAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
ISO_UTC_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
DATE_UTC_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")


def _is_strict_int(value):
    return type(value) is int


def _has_control_chars(text):
    return any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in text)


def _validate_single_line(value, field_name, max_len=None, reject_outer_ws=False):
    if not isinstance(value, str):
        raise ValueError(f"{field_name} must be a string")
    if _has_control_chars(value):
        raise ValueError(f"{field_name} must not contain control characters or newlines")
    stripped = value.strip()
    if not stripped:
        raise ValueError(f"{field_name} must be non-empty")
    if reject_outer_ws and value != stripped:
        raise ValueError(f"{field_name} must not have leading or trailing whitespace")
    if max_len is not None and len(stripped) > max_len:
        raise ValueError(f"{field_name} exceeds maximum length of {max_len} chars")
    return stripped


def validate_tag(tag):
    if not isinstance(tag, str) or not tag:
        raise ValueError("tag must be a non-empty string")
    if not TAG_RE.fullmatch(tag) or ".." in tag:
        raise ValueError(f"invalid release tag: {tag!r}")
    return tag


def validate_repo_url(repo_url):
    if not isinstance(repo_url, str) or not repo_url:
        raise ValueError("repo_url must be a non-empty string")
    if _has_control_chars(repo_url) or any(ch.isspace() for ch in repo_url):
        raise ValueError(f"invalid repo_url (whitespace/control chars): {repo_url!r}")
    cleaned = repo_url.rstrip("/")
    parsed = urllib.parse.urlsplit(cleaned)
    if parsed.scheme.lower() != "https":
        raise ValueError(f"repo_url must use https scheme (got {repo_url!r})")
    if not parsed.netloc or "@" in parsed.netloc or parsed.port is not None:
        raise ValueError(f"repo_url has invalid host: {repo_url!r}")
    if parsed.netloc.lower() != "github.com":
        raise ValueError(f"repo_url host must be github.com (got {repo_url!r})")
    if parsed.query or parsed.fragment or "\\" in parsed.path:
        raise ValueError(f"repo_url must not include query, fragment, or backslashes: {repo_url!r}")
    lower_path = parsed.path.lower()
    if any(tok in lower_path for tok in ("%2e", "%2f", "%5c", "%00")):
        raise ValueError(f"repo_url contains forbidden percent-encoded sequence: {repo_url!r}")
    segments = [seg for seg in parsed.path.split("/") if seg]
    if len(segments) != 2 or any(seg in (".", "..") for seg in segments):
        raise ValueError(f"repo_url must include exact /<owner>/<repo> path (got {repo_url!r})")
    canonical = f"https://github.com/{segments[0]}/{segments[1]}"
    if not (canonical.lower() + "/").startswith(ALLOWED_REPO_URL_PREFIXES):
        raise ValueError(
            f"repo_url must belong to official Era-Nova or legacy qrzbing org (got {repo_url!r})"
        )
    return canonical


def validate_https_url(url, field_name, *, allow_raw_host=True):
    if not isinstance(url, str) or not url:
        raise ValueError(f"{field_name} must be a non-empty string")
    if _has_control_chars(url) or any(ch.isspace() for ch in url):
        raise ValueError(f"{field_name} contains whitespace or control characters: {url!r}")
    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme.lower() != "https":
        raise ValueError(f"{field_name} must use https scheme (got {url!r})")
    if not parsed.netloc or "@" in parsed.netloc or parsed.port is not None:
        raise ValueError(f"{field_name} has invalid host: {url!r}")
    if parsed.query or parsed.fragment or "\\" in parsed.path:
        raise ValueError(f"{field_name} must not include query, fragment, or backslashes: {url!r}")
    lower_path = parsed.path.lower()
    if any(tok in lower_path for tok in ("%2e", "%2f", "%5c", "%00")):
        raise ValueError(f"{field_name} contains forbidden percent-encoded sequence: {url!r}")
    segments = [seg for seg in parsed.path.split("/") if seg]
    if len(segments) < 3 or any(seg in (".", "..") for seg in segments):
        raise ValueError(f"{field_name} has invalid path: {url!r}")
    prefixes = ALLOWED_OFFICIAL_URL_PREFIXES if allow_raw_host else ALLOWED_REPO_URL_PREFIXES
    if not url.lower().startswith(prefixes):
        raise ValueError(f"{field_name} is not an allowed official URL: {url!r}")
    return url


def parse_utc_timestamp(now_str=None):
    if now_str is None:
        dt = datetime.datetime.now(datetime.timezone.utc)
    else:
        if not isinstance(now_str, str) or not ISO_UTC_RE.fullmatch(now_str):
            raise ValueError(f"invalid UTC ISO-8601 timestamp (expected YYYY-MM-DDTHH:MM:SSZ): {now_str!r}")
        dt = datetime.datetime.strptime(now_str, "%Y-%m-%dT%H:%M:%SZ").replace(
            tzinfo=datetime.timezone.utc
        )
    return dt.strftime("%Y-%m-%dT%H:%M:%SZ"), dt.strftime("%Y-%m-%d")


def parse_android_manifest(manifest_path):
    if not manifest_path or not os.path.isfile(manifest_path):
        raise ValueError(f"AndroidManifest.xml not found: {manifest_path!r}")
    try:
        tree = ET.parse(manifest_path)
    except (ET.ParseError, OSError) as exc:
        raise ValueError(f"failed to parse AndroidManifest.xml ({manifest_path}): {exc}") from exc

    root = tree.getroot()
    if root.tag.split("}", 1)[-1] != "manifest":
        raise ValueError(f"AndroidManifest.xml root element must be <manifest> (got <{root.tag}>)")

    package_name = root.attrib.get("package", "")
    if package_name != EXPECTED_PACKAGE_NAME:
        raise ValueError(
            f"AndroidManifest.xml package must be {EXPECTED_PACKAGE_NAME!r} (got {package_name!r})"
        )

    vc_raw = root.attrib.get(ANDROID_NS + "versionCode", "")
    if not DIGITS_RE.fullmatch(vc_raw):
        raise ValueError(f"AndroidManifest.xml android:versionCode must be a positive integer (got {vc_raw!r})")
    version_code = int(vc_raw, 10)
    if version_code <= 0:
        raise ValueError(f"AndroidManifest.xml android:versionCode must be > 0 (got {version_code})")

    vn_raw = root.attrib.get(ANDROID_NS + "versionName", "")
    version_name = _validate_single_line(vn_raw, "android:versionName", reject_outer_ws=True)

    app = root.find("application")
    if app is None:
        raise ValueError("AndroidManifest.xml missing <application> element")

    proto_vals = []
    for md in app.findall("meta-data"):
        if md.attrib.get(ANDROID_NS + "name") == PROTOCOL_VERSION_META_NAME:
            proto_vals.append(md.attrib.get(ANDROID_NS + "value", ""))

    if len(proto_vals) != 1:
        raise ValueError(
            f"AndroidManifest.xml must declare exactly one <meta-data> for "
            f"{PROTOCOL_VERSION_META_NAME} (found {len(proto_vals)})"
        )
    pv_raw = proto_vals[0]
    if not DIGITS_RE.fullmatch(pv_raw):
        raise ValueError(
            f"{PROTOCOL_VERSION_META_NAME} must be a positive integer (got {pv_raw!r})"
        )
    protocol_version = int(pv_raw, 10)
    if protocol_version <= 0:
        raise ValueError(f"{PROTOCOL_VERSION_META_NAME} must be > 0 (got {protocol_version})")

    return {
        "packageName": package_name,
        "versionCode": version_code,
        "versionName": version_name,
        "protocolVersion": protocol_version,
    }


def compute_apk_digest(apk_path):
    if not apk_path or not os.path.isfile(apk_path):
        raise ValueError(f"APK file not found: {apk_path!r}")
    hasher = hashlib.sha256()
    size_bytes = 0
    try:
        with open(apk_path, "rb") as fh:
            while True:
                chunk = fh.read(65536)
                if not chunk:
                    break
                size_bytes += len(chunk)
                if size_bytes > MAX_APK_BYTES:
                    raise ValueError(
                        f"APK exceeds maximum allowed size of {MAX_APK_BYTES} bytes: {apk_path}"
                    )
                hasher.update(chunk)
    except OSError as exc:
        raise ValueError(f"failed to read APK ({apk_path}): {exc}") from exc

    if size_bytes <= 0:
        raise ValueError(f"APK must be non-empty (0 bytes): {apk_path}")

    return hasher.hexdigest().lower(), size_bytes


def serialize_manifest(manifest):
    return json.dumps(manifest, indent=2, ensure_ascii=False) + "\n"


def validate_manifest(manifest):
    if not isinstance(manifest, dict):
        raise ValueError("manifest must be a JSON object")

    schema_ver = manifest.get("schemaVersion")
    if not _is_strict_int(schema_ver) or schema_ver != SCHEMA_VERSION:
        raise ValueError(f"schemaVersion must equal {SCHEMA_VERSION} (got {schema_ver!r})")

    generated_at = manifest.get("generatedAt")
    if not isinstance(generated_at, str) or not ISO_UTC_RE.fullmatch(generated_at):
        raise ValueError(f"generatedAt must be UTC ISO-8601 YYYY-MM-DDTHH:MM:SSZ (got {generated_at!r})")
    datetime.datetime.strptime(generated_at, "%Y-%m-%dT%H:%M:%SZ")

    comp_id = manifest.get("id")
    if comp_id != COMPONENT_ID:
        raise ValueError(f"id must equal {COMPONENT_ID!r} (got {comp_id!r})")

    package_name = manifest.get("packageName")
    if package_name != EXPECTED_PACKAGE_NAME:
        raise ValueError(
            f"packageName must equal {EXPECTED_PACKAGE_NAME!r} (got {package_name!r})"
        )

    version_code = manifest.get("versionCode")
    if not _is_strict_int(version_code) or version_code <= 0:
        raise ValueError(f"versionCode must be a positive integer (got {version_code!r})")

    _validate_single_line(manifest.get("versionName"), "versionName", reject_outer_ws=True)

    sha256 = manifest.get("sha256")
    if not isinstance(sha256, str) or not SHA256_RE.fullmatch(sha256):
        raise ValueError(f"sha256 must be 64-char lowercase hex (got {sha256!r})")

    size_bytes = manifest.get("sizeBytes")
    if not _is_strict_int(size_bytes) or size_bytes <= 0 or size_bytes > MAX_APK_BYTES:
        raise ValueError(
            f"sizeBytes must be an integer in 1..{MAX_APK_BYTES} (got {size_bytes!r})"
        )

    validate_https_url(manifest.get("apkUrl"), "apkUrl", allow_raw_host=True)
    validate_https_url(manifest.get("releaseUrl"), "releaseUrl", allow_raw_host=False)

    min_host_vc = manifest.get("minHostVersionCode")
    if not _is_strict_int(min_host_vc) or min_host_vc < 0:
        raise ValueError(f"minHostVersionCode must be an integer >= 0 (got {min_host_vc!r})")

    proto_ver = manifest.get("protocolVersion")
    if not _is_strict_int(proto_ver) or proto_ver <= 0:
        raise ValueError(f"protocolVersion must be a positive integer (got {proto_ver!r})")

    date_str = manifest.get("date")
    if not isinstance(date_str, str) or not DATE_UTC_RE.fullmatch(date_str):
        raise ValueError(f"date must be UTC YYYY-MM-DD (got {date_str!r})")
    datetime.datetime.strptime(date_str, "%Y-%m-%d")

    summary = manifest.get("summary")
    if not isinstance(summary, dict):
        raise ValueError("summary must be a JSON object")
    for lang in ("en", "zh-CN"):
        _validate_single_line(summary.get(lang), f"summary.{lang}", max_len=MAX_SUMMARY_CHARS)

    encoded = serialize_manifest(manifest).encode("utf-8")
    if len(encoded) > MAX_SINGLE_MANIFEST_BYTES:
        raise ValueError(
            f"serialized manifest ({len(encoded)} B) exceeds {MAX_SINGLE_MANIFEST_BYTES} B limit"
        )
    return manifest


def generate_manifest(
    *,
    android_manifest_path,
    apk_path,
    tag,
    repo_url=DEFAULT_REPO_URL,
    min_host_version_code=DEFAULT_MIN_HOST_VERSION_CODE,
    summary_en=None,
    summary_zh=None,
    now_str=None,
):
    parsed = parse_android_manifest(android_manifest_path)
    clean_tag = validate_tag(tag)
    clean_repo_url = validate_repo_url(repo_url)

    if not _is_strict_int(min_host_version_code) or min_host_version_code < 0:
        raise ValueError(
            f"min_host_version_code must be an integer >= 0 (got {min_host_version_code!r})"
        )

    apk_basename = os.path.basename(apk_path or "")
    if not apk_basename or not BASENAME_RE.fullmatch(apk_basename) or ".." in apk_basename:
        raise ValueError(f"invalid APK filename: {apk_basename!r}")

    sha256, size_bytes = compute_apk_digest(apk_path)
    generated_at, date_str = parse_utc_timestamp(now_str)

    default_summary = f"Oronix UsbBridge {clean_tag}"
    resolved_en = _validate_single_line(
        default_summary if summary_en is None else summary_en,
        "summary.en",
        max_len=MAX_SUMMARY_CHARS,
    )
    resolved_zh = _validate_single_line(
        default_summary if summary_zh is None else summary_zh,
        "summary.zh-CN",
        max_len=MAX_SUMMARY_CHARS,
    )

    manifest = {
        "schemaVersion": SCHEMA_VERSION,
        "generatedAt": generated_at,
        "id": COMPONENT_ID,
        "packageName": parsed["packageName"],
        "versionCode": parsed["versionCode"],
        "versionName": parsed["versionName"],
        "sha256": sha256,
        "sizeBytes": size_bytes,
        "apkUrl": f"{clean_repo_url}/releases/download/{clean_tag}/{apk_basename}",
        "releaseUrl": f"{clean_repo_url}/releases/tag/{clean_tag}",
        "minHostVersionCode": min_host_version_code,
        "protocolVersion": parsed["protocolVersion"],
        "date": date_str,
        "summary": {
            "en": resolved_en,
            "zh-CN": resolved_zh,
        },
    }
    return validate_manifest(manifest)


def write_manifest(manifest, output_path):
    validate_manifest(manifest)
    payload = serialize_manifest(manifest).encode("utf-8")
    out_dir = os.path.dirname(os.path.abspath(output_path))
    os.makedirs(out_dir, exist_ok=True)
    fd, tmp_path = tempfile.mkstemp(prefix=".release-manifest-", suffix=".tmp", dir=out_dir)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(payload)
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, output_path)
    except BaseException:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise


def load_manifest(path):
    if not path or not os.path.isfile(path):
        raise ValueError(f"manifest file not found: {path!r}")
    try:
        with open(path, "rb") as fh:
            raw = fh.read(MAX_SINGLE_MANIFEST_BYTES + 1)
    except OSError as exc:
        raise ValueError(f"failed to read manifest ({path}): {exc}") from exc
    if len(raw) > MAX_SINGLE_MANIFEST_BYTES:
        raise ValueError(f"manifest exceeds {MAX_SINGLE_MANIFEST_BYTES} B limit: {path}")
    try:
        data = json.loads(raw.decode("utf-8-sig"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"invalid JSON in manifest ({path}): {exc}") from exc
    return validate_manifest(data)


def check_downgrade(existing_path, new_version_code):
    if not _is_strict_int(new_version_code) or new_version_code <= 0:
        raise ValueError(f"new_version_code must be a positive integer (got {new_version_code!r})")

    if not existing_path or not os.path.isfile(existing_path):
        return EXIT_OK, f"existing manifest not found ({existing_path}); safe to publish"

    try:
        with open(existing_path, "rb") as fh:
            raw = fh.read(MAX_SINGLE_MANIFEST_BYTES + 1)
        if len(raw) > MAX_SINGLE_MANIFEST_BYTES:
            return EXIT_OK, f"existing manifest exceeds {MAX_SINGLE_MANIFEST_BYTES} B; treating as malformed"
        data = json.loads(raw.decode("utf-8-sig"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        return EXIT_OK, f"existing manifest is malformed ({exc}); safe to publish"

    if not isinstance(data, dict):
        return EXIT_OK, "existing manifest root is not a JSON object; treating as malformed"

    existing_vc = data.get("versionCode")
    if not _is_strict_int(existing_vc) or existing_vc <= 0:
        return EXIT_OK, f"existing manifest has invalid versionCode ({existing_vc!r}); treating as malformed"

    if existing_vc > new_version_code:
        return (
            EXIT_DOWNGRADE,
            f"downgrade detected: existing versionCode={existing_vc} > new versionCode={new_version_code}",
        )
    return (
        EXIT_OK,
        f"safe to publish: existing versionCode={existing_vc} <= new versionCode={new_version_code}",
    )


def build_updates_entry(manifest):
    validate_manifest(manifest)
    return {
        "id": manifest["id"],
        "packageName": manifest["packageName"],
        "versionCode": manifest["versionCode"],
        "versionName": manifest["versionName"],
        "sha256": manifest["sha256"],
        "sizeBytes": manifest["sizeBytes"],
        "apkUrl": manifest["apkUrl"],
        "releaseUrl": manifest["releaseUrl"],
        "minHostVersionCode": manifest["minHostVersionCode"],
        "protocolVersion": manifest["protocolVersion"],
        "date": manifest["date"],
        "summary": {
            "en": manifest["summary"]["en"],
            "zh-CN": manifest["summary"]["zh-CN"],
        },
    }


def format_updates_snippet(manifest):
    entry = build_updates_entry(manifest)
    return f'"{manifest["id"]}": ' + json.dumps(entry, indent=2, ensure_ascii=False)


def parse_args(argv=None):
    parser = argparse.ArgumentParser(
        description="Generate and validate Oronix UsbBridge release-manifest.json (schema v1)."
    )
    parser.add_argument(
        "--android-manifest",
        default=DEFAULT_ANDROID_MANIFEST,
        help=f"Path to AndroidManifest.xml (default: {DEFAULT_ANDROID_MANIFEST})",
    )
    parser.add_argument(
        "--apk",
        default="",
        help="Path to signed release APK (required when generating a manifest)",
    )
    parser.add_argument(
        "--tag",
        default="",
        help="Git release tag, e.g. v1.0.0 (required when generating a manifest)",
    )
    parser.add_argument(
        "--repo-url",
        default=DEFAULT_REPO_URL,
        help=f"HTTPS repository URL (default: {DEFAULT_REPO_URL})",
    )
    parser.add_argument(
        "--output",
        default=DEFAULT_OUTPUT,
        help=f"Output path for release-manifest.json (default: {DEFAULT_OUTPUT})",
    )
    parser.add_argument(
        "--min-host-version-code",
        type=int,
        default=DEFAULT_MIN_HOST_VERSION_CODE,
        help=f"Minimum Oronix host versionCode (default: {DEFAULT_MIN_HOST_VERSION_CODE})",
    )
    parser.add_argument(
        "--summary-en",
        default=None,
        help="Optional English summary override (default: 'Oronix UsbBridge <tag>')",
    )
    parser.add_argument(
        "--summary-zh",
        default=None,
        help="Optional Simplified Chinese summary override (default: 'Oronix UsbBridge <tag>')",
    )
    parser.add_argument(
        "--now",
        default=None,
        help="Optional UTC timestamp override (YYYY-MM-DDTHH:MM:SSZ) for deterministic output",
    )
    parser.add_argument(
        "--from-manifest",
        default="",
        help="Operate on an existing release-manifest.json instead of generating a new one",
    )
    parser.add_argument(
        "--check-downgrade-against",
        default=None,
        help="Compare new versionCode against existing release-manifest.json (exit 0 safe, 10 downgrade)",
    )
    parser.add_argument(
        "--print-updates-snippet",
        action="store_true",
        help="Print legacy updates-v1.json 'usbbridge' entry snippet to stdout",
    )
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)

    try:
        manifest = None
        new_version_code = None

        if args.from_manifest:
            if args.apk or args.tag:
                raise ValueError("--from-manifest cannot be combined with --apk or --tag")
            manifest = load_manifest(args.from_manifest)
            new_version_code = manifest["versionCode"]
        elif args.apk or args.tag:
            if not args.apk or not args.tag:
                raise ValueError("both --apk and --tag are required to generate release-manifest.json")
            manifest = generate_manifest(
                android_manifest_path=args.android_manifest,
                apk_path=args.apk,
                tag=args.tag,
                repo_url=args.repo_url,
                min_host_version_code=args.min_host_version_code,
                summary_en=args.summary_en,
                summary_zh=args.summary_zh,
                now_str=args.now,
            )
            write_manifest(manifest, args.output)
            new_version_code = manifest["versionCode"]
        elif args.check_downgrade_against is not None:
            if args.print_updates_snippet:
                raise ValueError(
                    "--print-updates-snippet requires either --from-manifest or (--apk and --tag)"
                )
            parsed = parse_android_manifest(args.android_manifest)
            new_version_code = parsed["versionCode"]
        else:
            raise ValueError(
                "specify (--apk and --tag) to generate, --from-manifest to inspect, "
                "or --check-downgrade-against to compare versionCode"
            )

        if args.print_updates_snippet:
            print(format_updates_snippet(manifest))

        if args.check_downgrade_against is not None:
            rc, msg = check_downgrade(args.check_downgrade_against, new_version_code)
            print(msg, file=sys.stderr)
            return rc

        return EXIT_OK
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return EXIT_ERROR


if __name__ == "__main__":
    sys.exit(main())
