#!/usr/bin/env python3
"""Zero-external-dependency 7-point binary gate for oronix-usbbridge.apk.

Gates enforced:
  1. Zero <uses-permission> / <permission*> in both `aapt2 dump permissions`
     and compiled `AndroidManifest.xml`, plus <uses-feature android.hardware.usb.host
     required=false>
  2. Compiled `res/xml/usb_device_filter.xml` bound by `UsbBridgeAttachActivity`
     AND `UsbBridgeAttachActivity` disabled by default (`enabled=false`,
     `excludeFromRecents=true`, `noHistory=true`)
  3. Zero lib/ or *.so ZIP entries, at least one classes*.dex, and zero NATIVE
     methods in DEX (`dexdump`)
  4. Manifest & DEX contract verification: exact package, versionCode >= 1,
     minSdk=29/targetSdk=35, hardened <application>, PROTOCOL_VERSION == 1,
     <queries> only today.honkai.oronix, all 3 exported Manifest components
     exist in DEX with default <init>()V, and frozen IPC v1 Binder descriptors
     are preserved in DEX
  5. DEX purity (type_ids): zero Landroidx/, zero AlertDialog/Spinner, zero
     unexpected Ltoday/honkai/oronix/ refs outside usbbridge/, usb/UsbBridge*,
     core/CompanionPackageVerifier
  6. Static companion CLI asset (`assets/bin/arm64-v8a/oronix-usb-tools`):
     present in APK (DEFLATE), valid ELF64 little-endian EM_AARCH64 (183),
     0 PT_INTERP, 0 DT_NEEDED (APK size ceiling removed)
  7. Single-signer certificate SHA-256 verification via `apksigner verify`
     (reject multi-signer; optionally match --match-signer-apk and/or
     --expected-signer-sha256)
"""

import argparse
import hmac
import os
import re
import struct
import subprocess
import sys
import tempfile
import zipfile

EXPECTED_PKG = "today.honkai.oronix.usbbridge"
EXPECTED_HOST_PKG = "today.honkai.oronix"
PROTOCOL_VERSION_META = "today.honkai.oronix.usbbridge.PROTOCOL_VERSION"
USB_FILTER_XML_PATH = "res/xml/usb_device_filter.xml"
USB_TOOLS_ASSET_PATH = "assets/bin/arm64-v8a/oronix-usb-tools"
USB_ATTACH_META = "android.hardware.usb.action.USB_DEVICE_ATTACHED"
MIN_VERSION_CODE = 1
EXPECTED_MIN_SDK = 29
EXPECTED_TARGET_SDK = 35
EXPECTED_BINDER_DESCRIPTORS = (
    "today.honkai.oronix.usb.IUsbBridgeService",
    "today.honkai.oronix.usb.IUsbBridgeCallback",
)

ORONIX_DESC_PREFIX = "Ltoday/honkai/oronix/"

FORBIDDEN_PERM_TAGS = {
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


def run_cmd(argv):
    res = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip()
        raise RuntimeError(f"Command failed ({res.returncode}): {' '.join(argv)}\n{detail}")
    return res.stdout


class XmlNode:
    def __init__(self, tag, indent):
        self.tag = tag
        self.indent = indent
        self.attrs = {}
        self.children = []

    def iter_all(self):
        yield self
        for ch in self.children:
            yield from ch.iter_all()


def parse_aapt2_attr_value(raw_val):
    """Parse an aapt2 dump xmltree attribute RHS into (kind, value)."""
    s = raw_val.strip()
    m = re.match(r'^"((?:[^"\\]|\\.)*)"(?:\s+\(Raw:\s*"(?:[^"\\]|\\.)*"\))?$', s)
    if m:
        return ("str", m.group(1))
    m = re.match(r"^\(type\s+0x([0-9a-fA-F]+)\)0x([0-9a-fA-F]+)$", s)
    if m:
        t = int(m.group(1), 16)
        v = int(m.group(2), 16)
        if t == 0x12:
            return ("bool", v != 0)
        return ("int", v)
    if s == "true":
        return ("bool", True)
    if s == "false":
        return ("bool", False)
    if re.fullmatch(r"0x[0-9a-fA-F]+", s):
        return ("int", int(s, 16))
    if re.fullmatch(r"-?[0-9]+", s):
        return ("int", int(s, 10))
    return ("raw", s)


def parse_aapt2_xmltree(text):
    """Parse indented `aapt2 dump xmltree` output into an XmlNode tree."""
    root = XmlNode("__root__", -1)
    stack = [root]
    elem_re = re.compile(r"^(\s*)E:\s*([^\s(]+)")
    attr_re = re.compile(r"^(\s*)A:\s*(?:(?:https?://[^\s=]+|android):)?([A-Za-z0-9_.-]+)(?:\(0x[0-9a-fA-F]+\))?=(.*)$")

    for line in text.splitlines():
        em = elem_re.match(line)
        if em:
            indent = len(em.group(1))
            tag = em.group(2)
            while len(stack) > 1 and stack[-1].indent >= indent:
                stack.pop()
            node = XmlNode(tag, indent)
            stack[-1].children.append(node)
            stack.append(node)
            continue

        am = attr_re.match(line)
        if am and len(stack) > 1:
            indent = len(am.group(1))
            while len(stack) > 1 and stack[-1].indent >= indent:
                stack.pop()
            name = am.group(2)
            stack[-1].attrs[name] = parse_aapt2_attr_value(am.group(3))

    return root


def parse_aapt2_resource_files(resources_out):
    """Map '@0x<resId>' to file paths reported by `aapt2 dump resources`."""
    res_files = {}
    cur_id = None
    res_re = re.compile(r"^\s*resource\s+(0x[0-9a-fA-F]+)\s+")
    file_re = re.compile(r"\(file\)\s+(\S+)")
    for line in resources_out.splitlines():
        rm = res_re.match(line)
        if rm:
            cur_id = "@" + rm.group(1).lower()
            res_files.setdefault(cur_id, set())
            continue
        if cur_id is not None:
            fm = file_re.search(line)
            if fm:
                res_files[cur_id].add(fm.group(1))
    return res_files


def parse_dex_types(data, entry_name):
    """Pure-Python DEX parser returning (strings, type_descriptors, class_def_descriptors)."""
    if len(data) < 0x70:
        raise ValueError(f"{entry_name}: truncated DEX header ({len(data)} bytes)")
    magic = data[:8]
    if not (magic[:4] == b"dex\n" and magic[4:7].isdigit() and magic[7:8] == b"\x00"):
        raise ValueError(f"{entry_name}: invalid DEX magic {magic!r}")

    endian_tag = struct.unpack_from("<I", data, 0x28)[0]
    if endian_tag == 0x12345678:
        endian = "<"
    elif endian_tag == 0x78563412:
        endian = ">"
    else:
        raise ValueError(f"{entry_name}: invalid DEX endian_tag 0x{endian_tag:08x}")

    header_size = struct.unpack_from(endian + "I", data, 0x24)[0]
    if header_size < 0x70:
        raise ValueError(f"{entry_name}: invalid DEX header_size {header_size}")

    string_ids_size, string_ids_off = struct.unpack_from(endian + "II", data, 0x38)
    type_ids_size, type_ids_off = struct.unpack_from(endian + "II", data, 0x40)
    class_defs_size, class_defs_off = struct.unpack_from(endian + "II", data, 0x60)

    def read_string(idx):
        if idx >= string_ids_size:
            raise ValueError(f"{entry_name}: string_id {idx} >= {string_ids_size}")
        s_off = struct.unpack_from(endian + "I", data, string_ids_off + idx * 4)[0]
        pos = s_off
        for _ in range(5):
            if pos >= len(data):
                raise ValueError(f"{entry_name}: truncated ULEB128 at 0x{s_off:x}")
            b = data[pos]
            pos += 1
            if (b & 0x80) == 0:
                break
        end = data.find(b"\x00", pos)
        if end < 0:
            raise ValueError(f"{entry_name}: unterminated MUTF-8 string at 0x{s_off:x}")
        return data[pos:end].decode("utf-8", errors="replace")

    all_strings = [read_string(i) for i in range(string_ids_size)]

    type_descriptors = []
    for i in range(type_ids_size):
        desc_idx = struct.unpack_from(endian + "I", data, type_ids_off + i * 4)[0]
        if desc_idx >= len(all_strings):
            raise ValueError(f"{entry_name}: type_id string_idx {desc_idx} >= {len(all_strings)}")
        type_descriptors.append(all_strings[desc_idx])

    class_defs = []
    for i in range(class_defs_size):
        cls_idx = struct.unpack_from(endian + "I", data, class_defs_off + i * 32)[0]
        if cls_idx >= len(type_descriptors):
            raise ValueError(f"{entry_name}: class_def type_idx {cls_idx} >= {len(type_descriptors)}")
        class_defs.append(type_descriptors[cls_idx])

    return all_strings, type_descriptors, class_defs


def parse_dexdump(dexdump_bin, dex_path):
    """Parse classes, methods, and native methods from dexdump output."""
    out = run_cmd([dexdump_bin, dex_path])
    methods_by_cls = {}
    native_methods = []
    cur_cls = None
    last_name = None
    last_type = None
    in_methods = False

    for line in out.splitlines():
        mc = re.match(r"^\s*Class descriptor\s*:\s*'L([^;]+);'", line)
        if mc:
            cur_cls = mc.group(1).replace("/", ".")
            methods_by_cls.setdefault(cur_cls, set())
            last_name = None
            last_type = None
            in_methods = False
            continue
        if not cur_cls:
            continue
        if re.match(r"^\s*(Direct|Virtual) methods\s*-", line):
            in_methods = True
            last_name = None
            last_type = None
            continue
        if re.match(r"^\s*(Static|Instance) fields\s*-", line):
            in_methods = False
            last_name = None
            last_type = None
            continue
        if not in_methods:
            continue
        mn = re.match(r"^\s*name\s*:\s*'([^']+)'", line)
        if mn:
            last_name = mn.group(1)
            last_type = None
            continue
        mt = re.match(r"^\s*type\s*:\s*'(\([^']*\)[^']*)'", line)
        if mt and last_name is not None:
            last_type = mt.group(1)
            methods_by_cls[cur_cls].add(last_name + last_type)
            continue
        ma = re.match(r"^\s*access\s*:\s*0x([0-9a-fA-F]+)\s+\(([^)]+)\)", line)
        if ma and last_name is not None and last_type is not None:
            access_bits = int(ma.group(1), 16)
            if (access_bits & 0x0100) != 0 or "NATIVE" in ma.group(2).split():
                native_methods.append((cur_cls, last_name, last_type))
            last_name = None
            last_type = None

    return methods_by_cls, native_methods


def extract_single_signer_sha256(apksigner, apk_path):
    out = run_cmd([apksigner, "verify", "--verbose", "--print-certs", apk_path])
    num_match = re.search(r"^\s*Number of signers:\s*(\d+)\s*$", out, re.MULTILINE)
    if num_match is not None and int(num_match.group(1)) != 1:
        raise ValueError(f"{apk_path}: expected 1 signer, got {num_match.group(1)}")

    multi_signer = re.search(r"^\s*(?:V\d+(?:\.\d+)?\s+)?Signer #([2-9]|[1-9]\d+)\b", out, re.MULTILINE)
    if multi_signer is not None:
        raise ValueError(f"{apk_path}: multiple signers detected (Signer #{multi_signer.group(1)})")

    digest_re = re.compile(
        r"^\s*(?:Signer #\d+|V\d+(?:\.\d+)? Signer:)\s+certificate SHA-256 digest:\s*([0-9a-fA-F]{64})\s*$",
        re.MULTILINE,
    )
    digests = sorted({m.group(1).lower() for m in digest_re.finditer(out)})
    if len(digests) != 1:
        raise ValueError(f"{apk_path}: expected exactly 1 unique signer SHA-256 digest, found {len(digests)}: {digests}")
    return digests[0]


def normalize_sha256(raw):
    s = re.sub(r"[:\s]", "", raw).lower()
    if not re.fullmatch(r"[0-9a-f]{64}", s):
        raise ValueError(f"Invalid SHA-256 hex digest: {raw!r}")
    return s


def attr_as_bool(attr):
    if attr is None:
        return None
    kind, val = attr
    if kind == "bool":
        return val
    if kind == "int":
        return val != 0
    if kind == "str":
        if val == "true":
            return True
        if val == "false":
            return False
    return None


def attr_as_int(attr):
    if attr is None:
        return None
    kind, val = attr
    if kind == "int":
        return val
    if kind == "str" and re.fullmatch(r"-?[0-9]+", val):
        return int(val, 10)
    return None


def attr_as_str(attr):
    if attr is None:
        return None
    kind, val = attr
    if kind == "str":
        return val
    return None


def resolve_component_name(pkg, name):
    if not name:
        return ""
    if name.startswith("."):
        return pkg + name
    if "." not in name:
        return pkg + "." + name
    return name


def is_allowed_oronix_type(base_desc):
    if base_desc.startswith("Ltoday/honkai/oronix/usbbridge/"):
        return True
    if base_desc.startswith("Ltoday/honkai/oronix/usb/UsbBridge"):
        return True
    if base_desc == "Ltoday/honkai/oronix/core/CompanionPackageVerifier;" or base_desc.startswith(
        "Ltoday/honkai/oronix/core/CompanionPackageVerifier$"
    ):
        return True
    return False


def verify_static_aarch64_elf64(data, label):
    """Pure-Python ELF64 static-binary validator (EM_AARCH64, 0 PT_INTERP, 0 DT_NEEDED)."""
    if len(data) < 64:
        raise ValueError(f"{label}: truncated ELF64 header ({len(data)} bytes)")
    if data[:4] != b"\x7fELF":
        raise ValueError(f"{label}: invalid ELF magic {data[:4]!r}")
    if data[4] != 2:
        raise ValueError(f"{label}: expected ELFCLASS64 (2), got {data[4]}")
    if data[5] != 1:
        raise ValueError(f"{label}: expected ELFDATA2LSB (1), got {data[5]}")

    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_machine != 183:
        raise ValueError(f"{label}: expected EM_AARCH64 (183), got {e_machine}")
    if e_type not in (2, 3):
        raise ValueError(f"{label}: expected ET_EXEC (2) or ET_DYN (3), got {e_type}")

    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", data, 54)
    if e_phnum == 0 or e_phentsize < 56:
        raise ValueError(f"{label}: missing/invalid program header table (phnum={e_phnum}, phentsize={e_phentsize})")
    if e_phoff + e_phnum * e_phentsize > len(data):
        raise ValueError(f"{label}: program header table out of bounds")

    pt_load = 0
    pt_interp = 0
    dt_needed = 0

    def scan_dynamic_table(off, size, src_desc):
        nonlocal dt_needed
        if off + size > len(data):
            raise ValueError(f"{label}: {src_desc} out of bounds")
        pos = off
        end = off + size
        while pos + 16 <= end:
            d_tag, _d_val = struct.unpack_from("<qQ", data, pos)
            pos += 16
            if d_tag == 0:  # DT_NULL
                break
            if d_tag == 1:  # DT_NEEDED
                dt_needed += 1

    for i in range(e_phnum):
        p_off = e_phoff + i * e_phentsize
        p_type, _p_flags, seg_off, _vaddr, _paddr, seg_filesz, _memsz, _align = struct.unpack_from(
            "<IIQQQQQQ", data, p_off
        )
        if p_type == 1:  # PT_LOAD
            pt_load += 1
        elif p_type == 3:  # PT_INTERP
            pt_interp += 1
        elif p_type == 2:  # PT_DYNAMIC
            scan_dynamic_table(seg_off, seg_filesz, "PT_DYNAMIC")

    if e_shoff > 0 and e_shnum > 0 and e_shentsize >= 64:
        if e_shoff + e_shnum * e_shentsize > len(data):
            raise ValueError(f"{label}: section header table out of bounds")
        for i in range(e_shnum):
            sh_off = e_shoff + i * e_shentsize
            _sh_name, sh_type, _sh_flags, _sh_addr, sec_off, sec_size = struct.unpack_from(
                "<IIQQQQ", data, sh_off
            )
            if sh_type == 6:  # SHT_DYNAMIC
                scan_dynamic_table(sec_off, sec_size, "SHT_DYNAMIC")

    if pt_load < 1:
        raise ValueError(f"{label}: missing PT_LOAD segments")
    if pt_interp != 0:
        raise ValueError(f"{label}: forbidden PT_INTERP count={pt_interp} (must be static)")
    if dt_needed != 0:
        raise ValueError(f"{label}: forbidden DT_NEEDED count={dt_needed} (must have 0 shared libs)")

    return "ET_DYN" if e_type == 3 else "ET_EXEC"


def main():
    parser = argparse.ArgumentParser(description="Verify Oronix UsbBridge APK against 7 binary gates.")
    parser.add_argument("--apk", required=True, help="Path to built oronix-usbbridge.apk")
    parser.add_argument("--aapt2", required=True, help="Path to Android build-tools aapt2")
    parser.add_argument("--apksigner", required=True, help="Path to Android build-tools apksigner")
    parser.add_argument("--dexdump", required=True, help="Path to Android build-tools dexdump")
    parser.add_argument("--match-signer-apk", default="", help="Optional reference APK whose signer SHA-256 must match")
    parser.add_argument("--expected-signer-sha256", default="", help="Optional expected 64-hex signer certificate SHA-256")
    parser.add_argument("--max-bytes", type=int, default=0, help=argparse.SUPPRESS)
    args = parser.parse_args()

    if not os.path.isfile(args.apk):
        print(f"ERROR: APK not found: {args.apk}", file=sys.stderr)
        return 1

    print(f"=== Oronix UsbBridge APK Binary Gate ({args.apk}) ===")
    failures = 0

    def report_pass(msg):
        print(f"  [PASS] {msg}")

    def report_fail(msg):
        nonlocal failures
        print(f"  [FAIL] {msg}", file=sys.stderr)
        failures += 1

    # Shared pre-reads
    perms_out = run_cmd([args.aapt2, "dump", "permissions", args.apk])
    manifest_xml_out = run_cmd([args.aapt2, "dump", "xmltree", args.apk, "--file", "AndroidManifest.xml"])
    manifest_root = parse_aapt2_xmltree(manifest_xml_out)
    resources_out = run_cmd([args.aapt2, "dump", "resources", args.apk])
    res_files_by_id = parse_aapt2_resource_files(resources_out)

    manifest_nodes = [n for n in manifest_root.children if n.tag == "manifest"]
    manifest = manifest_nodes[0] if manifest_nodes else None
    app_nodes = [n for n in (manifest.children if manifest else []) if n.tag == "application"]
    app = app_nodes[0] if app_nodes else None

    # ------------------------------------------------------------------
    # Gate 1: Zero <uses-permission> / <permission*> + usb.host required=false
    # ------------------------------------------------------------------
    g1_errs = []
    for line in perms_out.splitlines():
        s = line.strip()
        if not s or s.startswith("package:"):
            continue
        g1_errs.append(f"aapt2 permissions entry: {s}")
    for node in manifest_root.iter_all():
        if node.tag in FORBIDDEN_PERM_TAGS:
            g1_errs.append(f"manifest element <{node.tag}>")

    usb_feature_found = False
    if manifest is not None:
        for ch in manifest.children:
            if ch.tag != "uses-feature":
                continue
            fname = attr_as_str(ch.attrs.get("name"))
            freq = attr_as_bool(ch.attrs.get("required"))
            if fname == "android.hardware.usb.host":
                if freq is not False:
                    g1_errs.append(f"uses-feature android.hardware.usb.host must set required=false (got {ch.attrs.get('required')!r})")
                else:
                    usb_feature_found = True
            else:
                g1_errs.append(f"unexpected <uses-feature>: {fname!r}")
    if not usb_feature_found:
        g1_errs.append("missing <uses-feature android.hardware.usb.host required=false>")

    if g1_errs:
        for e in g1_errs:
            report_fail(f"1. Permission/feature gate violated: {e}")
    else:
        report_pass("1. Zero <uses-permission> / <permission*> & android.hardware.usb.host required=false")

    # ------------------------------------------------------------------
    # Gate 2: UsbBridgeAttachActivity disabled by default + usb_device_filter.xml
    # ------------------------------------------------------------------
    g2_errs = []
    usb_res_ref = None
    attach_node = None
    if app is not None:
        manifest_pkg = attr_as_str(manifest.attrs.get("package")) or EXPECTED_PKG
        for ch in app.children:
            if ch.tag != "activity":
                continue
            fqcn = resolve_component_name(manifest_pkg, attr_as_str(ch.attrs.get("name")) or "")
            if fqcn == EXPECTED_PKG + ".UsbBridgeAttachActivity":
                attach_node = ch
                for md in ch.children:
                    if md.tag == "meta-data" and attr_as_str(md.attrs.get("name")) == USB_ATTACH_META:
                        raw_res = md.attrs.get("resource")
                        if raw_res is not None:
                            usb_res_ref = str(raw_res[1]).lower()

    if attach_node is None:
        g2_errs.append("Missing UsbBridgeAttachActivity in compiled AndroidManifest.xml")
    else:
        if attr_as_bool(attach_node.attrs.get("enabled")) is not False:
            g2_errs.append(
                f"UsbBridgeAttachActivity must default to enabled=false (got {attach_node.attrs.get('enabled')!r})"
            )
        if attr_as_bool(attach_node.attrs.get("excludeFromRecents")) is not True:
            g2_errs.append("UsbBridgeAttachActivity must set excludeFromRecents=true")
        if attr_as_bool(attach_node.attrs.get("noHistory")) is not True:
            g2_errs.append("UsbBridgeAttachActivity must set noHistory=true")

    if not usb_res_ref:
        g2_errs.append("UsbBridgeAttachActivity missing USB_DEVICE_ATTACHED resource meta-data")
    else:
        bound_files = res_files_by_id.get(usb_res_ref, set())
        if bound_files != {USB_FILTER_XML_PATH}:
            g2_errs.append(
                f"USB_DEVICE_ATTACHED resource {usb_res_ref} resolved to {sorted(bound_files)!r} (expected {[USB_FILTER_XML_PATH]!r})"
            )

    try:
        filter_xml_out = run_cmd([args.aapt2, "dump", "xmltree", args.apk, "--file", USB_FILTER_XML_PATH])
        filter_root = parse_aapt2_xmltree(filter_xml_out)
        res_nodes = [n for n in filter_root.children if n.tag == "resources"]
        if len(res_nodes) != 1:
            g2_errs.append(f"Expected 1 <resources> root in {USB_FILTER_XML_PATH}, found {len(res_nodes)}")
        else:
            usb_devs = [n for n in res_nodes[0].children if n.tag == "usb-device"]
            if len(usb_devs) < 1:
                g2_errs.append(f"{USB_FILTER_XML_PATH} missing <usb-device /> element")
    except Exception as e:
        g2_errs.append(f"Failed to read/parse {USB_FILTER_XML_PATH}: {e}")

    if g2_errs:
        for e in g2_errs:
            report_fail(f"2. Opt-in attach handler gate violated: {e}")
    else:
        report_pass("2. UsbBridgeAttachActivity disabled by default & usb_device_filter.xml verified")

    # ------------------------------------------------------------------
    # Gate 3: Zero lib/ or *.so entries, >=1 classes*.dex, 0 NATIVE methods
    # ------------------------------------------------------------------
    dex_blobs = []
    native_entries = []
    with zipfile.ZipFile(args.apk, "r") as zf:
        for info in zf.infolist():
            name = info.filename
            low = name.lower()
            if low.startswith("lib/") or "/lib/" in low or low.endswith(".so"):
                native_entries.append(name)
            if re.fullmatch(r"classes[0-9]*\.dex", name):
                dex_blobs.append((name, zf.read(name)))

    all_dex_strings = set()
    all_type_ids = set()
    all_methods_by_cls = {}
    all_native_methods = []
    dex_parse_errs = []

    with tempfile.TemporaryDirectory(prefix="usbbridge-verify-") as tmpdir:
        for dex_name, dex_data in sorted(dex_blobs):
            try:
                d_strs, t_ids, _ = parse_dex_types(dex_data, dex_name)
                all_dex_strings.update(d_strs)
                all_type_ids.update(t_ids)
            except Exception as e:
                dex_parse_errs.append(f"{dex_name} header/type parse error: {e}")

            dex_path = os.path.join(tmpdir, dex_name)
            with open(dex_path, "wb") as fh:
                fh.write(dex_data)
            try:
                m_by_cls, n_methods = parse_dexdump(args.dexdump, dex_path)
                for cls_name, sigs in m_by_cls.items():
                    all_methods_by_cls.setdefault(cls_name, set()).update(sigs)
                all_native_methods.extend(n_methods)
            except Exception as e:
                dex_parse_errs.append(f"{dex_name} dexdump error: {e}")

    g3_errs = []
    if native_entries:
        g3_errs.append(f"Native libraries forbidden in UsbBridge APK: {native_entries}")
    if not dex_blobs:
        g3_errs.append("Missing classes*.dex in APK")
    g3_errs.extend(dex_parse_errs)
    if all_native_methods:
        g3_errs.append(f"UsbBridge DEX must not declare NATIVE methods: {all_native_methods}")

    if g3_errs:
        for e in g3_errs:
            report_fail(f"3. Native/DEX gate violated: {e}")
    else:
        report_pass(
            f"3. Zero lib/ or *.so entries, {len(dex_blobs)} DEX file(s), 0 NATIVE methods ({len(all_methods_by_cls)} classes)"
        )

    # ------------------------------------------------------------------
    # Gate 4: Manifest & DEX contract verification
    # ------------------------------------------------------------------
    g4_errs = []

    pkg = ""
    ver_code = None
    proto_ver = None
    if manifest is None:
        g4_errs.append("Missing <manifest> element")
    else:
        pkg = attr_as_str(manifest.attrs.get("package")) or ""
        if pkg != EXPECTED_PKG:
            g4_errs.append(f'package must be "{EXPECTED_PKG}" (got {pkg!r})')

        ver_code = attr_as_int(manifest.attrs.get("versionCode"))
        if ver_code is None or ver_code < MIN_VERSION_CODE:
            g4_errs.append(f"versionCode must be >= {MIN_VERSION_CODE} (got {manifest.attrs.get('versionCode')!r})")

        uses_sdk_nodes = [n for n in manifest.children if n.tag == "uses-sdk"]
        if len(uses_sdk_nodes) != 1:
            g4_errs.append(f"Expected exactly 1 <uses-sdk> element (found {len(uses_sdk_nodes)})")
        else:
            min_sdk = attr_as_int(uses_sdk_nodes[0].attrs.get("minSdkVersion"))
            target_sdk = attr_as_int(uses_sdk_nodes[0].attrs.get("targetSdkVersion"))
            if min_sdk != EXPECTED_MIN_SDK:
                g4_errs.append(f"minSdkVersion must be {EXPECTED_MIN_SDK} (got {uses_sdk_nodes[0].attrs.get('minSdkVersion')!r})")
            if target_sdk != EXPECTED_TARGET_SDK:
                g4_errs.append(f"targetSdkVersion must be {EXPECTED_TARGET_SDK} (got {uses_sdk_nodes[0].attrs.get('targetSdkVersion')!r})")

        queries_nodes = [n for n in manifest.children if n.tag == "queries"]
        if len(queries_nodes) != 1:
            g4_errs.append(f"Expected exactly 1 <queries> element (found {len(queries_nodes)})")
        else:
            q_pkgs = []
            for ch in queries_nodes[0].children:
                if ch.tag != "package":
                    g4_errs.append(f"<queries> must only contain <package>, found <{ch.tag}>")
                else:
                    q_pkgs.append(attr_as_str(ch.attrs.get("name")))
            if q_pkgs != [EXPECTED_HOST_PKG]:
                g4_errs.append(f'<queries> must contain only "{EXPECTED_HOST_PKG}" (got {q_pkgs!r})')

    if app is None:
        g4_errs.append("Missing <application> element")
    else:
        if "name" in app.attrs:
            g4_errs.append(f"Unexpected <application android:name> declared: {app.attrs.get('name')!r}")
        if attr_as_bool(app.attrs.get("allowBackup")) is not False:
            g4_errs.append(f'application allowBackup must be false (got {app.attrs.get("allowBackup")!r})')
        if attr_as_bool(app.attrs.get("fullBackupContent")) is not False:
            g4_errs.append(f'application fullBackupContent must be false (got {app.attrs.get("fullBackupContent")!r})')
        if attr_as_bool(app.attrs.get("extractNativeLibs")) is not False:
            g4_errs.append(f'application extractNativeLibs must be false (got {app.attrs.get("extractNativeLibs")!r})')
        if attr_as_bool(app.attrs.get("usesCleartextTraffic")) is not False:
            g4_errs.append(f'application usesCleartextTraffic must be false (got {app.attrs.get("usesCleartextTraffic")!r})')

        meta_map = {}
        for ch in app.children:
            if ch.tag == "meta-data":
                k = attr_as_str(ch.attrs.get("name"))
                if k:
                    meta_map[k] = ch.attrs.get("value")
        proto_ver = attr_as_int(meta_map.get(PROTOCOL_VERSION_META))
        if proto_ver != 1:
            g4_errs.append(
                f"Missing/invalid {PROTOCOL_VERSION_META} meta-data (expected 1, got {meta_map.get(PROTOCOL_VERSION_META)!r})"
            )

        found_components = set()
        for ch in app.children:
            if ch.tag not in COMPONENT_TAGS:
                continue
            raw_name = attr_as_str(ch.attrs.get("name")) or ""
            fqcn = resolve_component_name(pkg or EXPECTED_PKG, raw_name)
            comp_key = (ch.tag, fqcn)
            if comp_key in found_components:
                g4_errs.append(f"Manifest declares duplicate component: {comp_key}")
            found_components.add(comp_key)
            if attr_as_bool(ch.attrs.get("exported")) is not True:
                g4_errs.append(f"Manifest <{ch.tag}> {fqcn} must set exported=true (got {ch.attrs.get('exported')!r})")

        missing = sorted(EXPECTED_COMPONENTS - found_components)
        extra = sorted(found_components - EXPECTED_COMPONENTS)
        if missing:
            g4_errs.append(f"Manifest missing expected components: {missing}")
        if extra:
            g4_errs.append(f"Manifest declares unexpected components: {extra}")

        for tag, fqcn in sorted(EXPECTED_COMPONENTS):
            if fqcn not in all_methods_by_cls:
                g4_errs.append(f"Manifest <{tag}> class missing in DEX: {fqcn}")
            elif "<init>()V" not in all_methods_by_cls[fqcn]:
                g4_errs.append(f"Manifest <{tag}> class missing default <init>()V in DEX: {fqcn}")

        for desc in EXPECTED_BINDER_DESCRIPTORS:
            if desc not in all_dex_strings:
                g4_errs.append(f"Missing frozen Binder descriptor in DEX string pool: {desc}")

    if g4_errs:
        for e in g4_errs:
            report_fail(f"4. Manifest/DEX contract gate violated: {e}")
    else:
        report_pass(
            f"4. Manifest & DEX contracts verified (pkg={pkg}, vc={ver_code}, sdk=29..35, PROTOCOL_VERSION={proto_ver}, <queries>={EXPECTED_HOST_PKG}, 3 components + <init>()V + Binder descriptors)"
        )

    # ------------------------------------------------------------------
    # Gate 5: DEX purity (type_ids)
    # ------------------------------------------------------------------
    g5_errs = []
    for desc in sorted(all_type_ids):
        base = desc.lstrip("[")
        if base.startswith("Landroidx/"):
            g5_errs.append(f"Forbidden AndroidX type_id reference: {desc}")
        if base == "Landroid/app/AlertDialog;" or base.startswith("Landroid/app/AlertDialog$"):
            g5_errs.append(f"Forbidden AlertDialog type_id reference: {desc}")
        if base == "Landroid/widget/Spinner;" or base.startswith("Landroid/widget/Spinner$"):
            g5_errs.append(f"Forbidden Spinner type_id reference: {desc}")
        if base.startswith(ORONIX_DESC_PREFIX) and not is_allowed_oronix_type(base):
            g5_errs.append(f"Unexpected Oronix type_id reference outside allowlist: {desc}")

    if g5_errs:
        for e in g5_errs:
            report_fail(f"5. DEX purity gate violated: {e}")
    else:
        report_pass(
            f"5. DEX purity clean ({len(all_type_ids)} types, 0 AndroidX/AlertDialog/Spinner, 0 unexpected Oronix refs)"
        )

    # ------------------------------------------------------------------
    # Gate 6: Static aarch64-musl asset verification (no APK size ceiling)
    # ------------------------------------------------------------------
    apk_size = os.path.getsize(args.apk)
    g6_errs = []
    asset_info = None
    asset_data = None
    with zipfile.ZipFile(args.apk, "r") as zf:
        for info in zf.infolist():
            if info.filename == USB_TOOLS_ASSET_PATH:
                asset_info = info
                asset_data = zf.read(info.filename)
                break

    elf_kind = ""
    if asset_info is None or asset_data is None:
        g6_errs.append(f"Missing required static binary asset: {USB_TOOLS_ASSET_PATH}")
    else:
        if asset_info.compress_type != zipfile.ZIP_DEFLATED:
            g6_errs.append(f"{USB_TOOLS_ASSET_PATH} must be DEFLATE compressed (got compress_type={asset_info.compress_type})")
        try:
            elf_kind = verify_static_aarch64_elf64(asset_data, USB_TOOLS_ASSET_PATH)
        except Exception as e:
            g6_errs.append(str(e))

    if g6_errs:
        for e in g6_errs:
            report_fail(f"6. Static asset gate violated: {e}")
    else:
        report_pass(
            f"6. Static asset {USB_TOOLS_ASSET_PATH} verified "
            f"(ELF64 LE EM_AARCH64 {elf_kind}, 0 PT_INTERP, 0 DT_NEEDED, "
            f"{len(asset_data):,} B raw / {asset_info.compress_size:,} B deflate; APK {apk_size:,} B)"
        )

    # ------------------------------------------------------------------
    # Gate 7: Single-signer certificate SHA-256 verification
    # ------------------------------------------------------------------
    g7_errs = []
    apk_sha = ""
    try:
        apk_sha = extract_single_signer_sha256(args.apksigner, args.apk)
    except Exception as e:
        g7_errs.append(str(e))

    matched_targets = []
    if not g7_errs and args.match_signer_apk:
        if not os.path.isfile(args.match_signer_apk):
            g7_errs.append(f"--match-signer-apk not found: {args.match_signer_apk}")
        else:
            try:
                ref_sha = extract_single_signer_sha256(args.apksigner, args.match_signer_apk)
                if not hmac.compare_digest(apk_sha, ref_sha):
                    g7_errs.append(
                        f"Signer SHA-256 mismatch vs {args.match_signer_apk}: usbbridge={apk_sha} != ref={ref_sha}"
                    )
                else:
                    matched_targets.append(f"matched {os.path.basename(args.match_signer_apk)}")
            except Exception as e:
                g7_errs.append(str(e))

    if not g7_errs and args.expected_signer_sha256:
        try:
            exp_sha = normalize_sha256(args.expected_signer_sha256)
            if not hmac.compare_digest(apk_sha, exp_sha):
                g7_errs.append(f"Signer SHA-256 mismatch vs expected: usbbridge={apk_sha} != expected={exp_sha}")
            else:
                matched_targets.append("matched expected SHA-256")
        except Exception as e:
            g7_errs.append(str(e))

    if g7_errs:
        for e in g7_errs:
            report_fail(f"7. Signer gate violated: {e}")
    else:
        suffix = f" ({', '.join(matched_targets)})" if matched_targets else ""
        report_pass(f"7. Single signer verified: sha256={apk_sha}{suffix}")

    if failures > 0:
        print(f"=== APK binary gate FAILED ({failures} failure(s)) ===", file=sys.stderr)
        return 1
    print("=== APK binary gate PASSED (7/7) ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
