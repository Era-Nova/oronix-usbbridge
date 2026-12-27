#!/usr/bin/env python3
"""Offline unit tests for tools/gen-release-manifest.py."""

import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPT_PATH = os.path.join(REPO_ROOT, "tools", "gen-release-manifest.py")
REPO_MANIFEST_PATH = os.path.join(REPO_ROOT, "AndroidManifest.xml")


def _load_module():
    spec = importlib.util.spec_from_file_location("gen_release_manifest", SCRIPT_PATH)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


MOD = _load_module()


def _make_android_manifest(
    package="today.honkai.oronix.usbbridge",
    version_code="1",
    version_name="1.0.0",
    protocol_version="1",
    include_protocol_meta=True,
    duplicate_protocol_meta=False,
    include_application=True,
):
    meta_lines = []
    if include_protocol_meta:
        meta_lines.append(
            f'        <meta-data android:name="today.honkai.oronix.usbbridge.PROTOCOL_VERSION" '
            f'android:value="{protocol_version}" />'
        )
        if duplicate_protocol_meta:
            meta_lines.append(
                f'        <meta-data android:name="today.honkai.oronix.usbbridge.PROTOCOL_VERSION" '
                f'android:value="{protocol_version}" />'
            )
    app_block = ""
    if include_application:
        app_block = "<application>\n" + "\n".join(meta_lines) + "\n    </application>"
    return (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<manifest xmlns:android="http://schemas.android.com/apk/res/android"\n'
        f'    package="{package}"\n'
        f'    android:versionCode="{version_code}"\n'
        f'    android:versionName="{version_name}">\n'
        f"    {app_block}\n"
        "</manifest>\n"
    )


class TestGenReleaseManifest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="test-usbbridge-manifest-")
        self.tmpdir = self._tmp.name

    def tearDown(self):
        self._tmp.cleanup()

    def _write_file(self, rel_path, content):
        full = os.path.join(self.tmpdir, rel_path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        mode = "wb" if isinstance(content, (bytes, bytearray)) else "w"
        kwargs = {} if mode == "wb" else {"encoding": "utf-8"}
        with open(full, mode, **kwargs) as fh:
            fh.write(content)
        return full

    def _run_cli(self, *args):
        return subprocess.run(
            [sys.executable, SCRIPT_PATH, *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            cwd=REPO_ROOT,
        )

    def test_generate_from_repo_android_manifest_schema_v1(self):
        repo_meta = MOD.parse_android_manifest(REPO_MANIFEST_PATH)
        repo_vn = repo_meta["versionName"]
        repo_tag = f"v{repo_vn}"
        apk_bytes = b"PK\x03\x04fake-signed-usbbridge-apk-payload" * 16
        expected_sha = hashlib.sha256(apk_bytes).hexdigest()
        apk_name = f"oronix-usbbridge-{repo_tag}.apk"
        apk_path = self._write_file(apk_name, apk_bytes)
        out_path = os.path.join(self.tmpdir, "build", "release-manifest.json")

        res = self._run_cli(
            "--android-manifest",
            REPO_MANIFEST_PATH,
            "--apk",
            apk_path,
            "--tag",
            repo_tag,
            "--repo-url",
            "https://github.com/Era-Nova/oronix-usbbridge/",
            "--now",
            "2026-12-26T06:58:58Z",
            "--output",
            out_path,
        )
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        self.assertEqual(res.stdout, "")
        self.assertTrue(os.path.isfile(out_path))

        with open(out_path, "rb") as fh:
            raw_bytes = fh.read()
        self.assertLessEqual(len(raw_bytes), MOD.MAX_SINGLE_MANIFEST_BYTES)
        data = json.loads(raw_bytes.decode("utf-8"))

        self.assertEqual(
            list(data.keys()),
            [
                "schemaVersion",
                "generatedAt",
                "id",
                "packageName",
                "versionCode",
                "versionName",
                "sha256",
                "sizeBytes",
                "apkUrl",
                "releaseUrl",
                "minHostVersionCode",
                "protocolVersion",
                "date",
                "summary",
            ],
        )
        self.assertEqual(data["schemaVersion"], 1)
        self.assertEqual(data["generatedAt"], "2026-12-26T06:58:58Z")
        self.assertEqual(data["id"], "usbbridge")
        self.assertEqual(data["packageName"], "today.honkai.oronix.usbbridge")
        self.assertEqual(data["versionCode"], repo_meta["versionCode"])
        self.assertEqual(data["versionName"], repo_vn)
        self.assertEqual(data["sha256"], expected_sha)
        self.assertRegex(data["sha256"], r"^[0-9a-f]{64}$")
        self.assertEqual(data["sizeBytes"], len(apk_bytes))
        self.assertEqual(
            data["apkUrl"],
            f"https://github.com/Era-Nova/oronix-usbbridge/releases/download/{repo_tag}/{apk_name}",
        )
        self.assertEqual(
            data["releaseUrl"],
            f"https://github.com/Era-Nova/oronix-usbbridge/releases/tag/{repo_tag}",
        )
        self.assertEqual(data["minHostVersionCode"], 28)
        self.assertEqual(data["protocolVersion"], 1)
        self.assertEqual(data["date"], "2026-12-26")
        self.assertEqual(
            data["summary"],
            {
                "en": f"Oronix UsbBridge {repo_tag}",
                "zh-CN": f"Oronix UsbBridge {repo_tag}",
            },
        )

    def test_configurable_min_host_protocol_and_localized_summary(self):
        xml_path = self._write_file(
            "AndroidManifest.xml",
            _make_android_manifest(version_code="5", version_name="1.2.0", protocol_version="2"),
        )
        apk_path = self._write_file("oronix-usbbridge-v1.2.0.apk", b"apk-v1.2.0")
        out_path = os.path.join(self.tmpdir, "release-manifest.json")

        res = self._run_cli(
            "--android-manifest",
            xml_path,
            "--apk",
            apk_path,
            "--tag",
            "v1.2.0",
            "--min-host-version-code",
            "32",
            "--summary-en",
            "Oronix UsbBridge v1.2.0 — USB audio & serial fixes",
            "--summary-zh",
            "Oronix UsbBridge v1.2.0 — USB 串口与稳定性修复",
            "--output",
            out_path,
        )
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        with open(out_path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        self.assertEqual(data["versionCode"], 5)
        self.assertEqual(data["versionName"], "1.2.0")
        self.assertEqual(data["minHostVersionCode"], 32)
        self.assertEqual(data["protocolVersion"], 2)
        self.assertRegex(data["generatedAt"], r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
        self.assertRegex(data["date"], r"^\d{4}-\d{2}-\d{2}$")
        self.assertEqual(data["date"], data["generatedAt"][:10])
        self.assertEqual(data["summary"]["en"], "Oronix UsbBridge v1.2.0 — USB audio & serial fixes")
        self.assertEqual(data["summary"]["zh-CN"], "Oronix UsbBridge v1.2.0 — USB 串口与稳定性修复")

    def test_print_updates_snippet_during_generate_and_from_manifest(self):
        repo_meta = MOD.parse_android_manifest(REPO_MANIFEST_PATH)
        repo_tag = f"v{repo_meta['versionName']}"
        apk_path = self._write_file(f"oronix-usbbridge-{repo_tag}.apk", b"snippet-apk-bytes")
        out_path = os.path.join(self.tmpdir, "release-manifest.json")

        res_gen = self._run_cli(
            "--android-manifest",
            REPO_MANIFEST_PATH,
            "--apk",
            apk_path,
            "--tag",
            repo_tag,
            "--now",
            "2026-12-26T06:58:58Z",
            "--output",
            out_path,
            "--print-updates-snippet",
        )
        self.assertEqual(res_gen.returncode, 0, msg=res_gen.stderr)
        self.assertTrue(res_gen.stdout.startswith('"usbbridge": {'))

        parsed_obj = json.loads("{" + res_gen.stdout + "}")
        self.assertIn("usbbridge", parsed_obj)
        entry = parsed_obj["usbbridge"]
        self.assertNotIn("schemaVersion", entry)
        self.assertNotIn("generatedAt", entry)
        self.assertEqual(entry["id"], "usbbridge")
        self.assertEqual(entry["packageName"], "today.honkai.oronix.usbbridge")
        self.assertEqual(entry["minHostVersionCode"], 28)
        self.assertEqual(entry["protocolVersion"], 1)
        self.assertEqual(entry["sizeBytes"], len(b"snippet-apk-bytes"))
        self.assertEqual(entry["sha256"], hashlib.sha256(b"snippet-apk-bytes").hexdigest())

        res_from = self._run_cli(
            "--from-manifest",
            out_path,
            "--print-updates-snippet",
        )
        self.assertEqual(res_from.returncode, 0, msg=res_from.stderr)
        self.assertEqual(res_from.stdout, res_gen.stdout)

    def test_downgrade_check_exit_codes(self):
        xml_path = self._write_file(
            "AndroidManifest.xml",
            _make_android_manifest(version_code="5", version_name="1.5.0"),
        )
        apk_path = self._write_file("oronix-usbbridge-v1.5.0.apk", b"apk-v5")
        candidate_path = os.path.join(self.tmpdir, "candidate.json")
        gen_res = self._run_cli(
            "--android-manifest",
            xml_path,
            "--apk",
            apk_path,
            "--tag",
            "v1.5.0",
            "--output",
            candidate_path,
        )
        self.assertEqual(gen_res.returncode, 0, msg=gen_res.stderr)

        # 1. Newer candidate (existing=4 < new=5) -> exit 0
        older_existing = self._write_file("existing-v4.json", json.dumps({"versionCode": 4}))
        r = self._run_cli("--from-manifest", candidate_path, "--check-downgrade-against", older_existing)
        self.assertEqual(r.returncode, 0, msg=r.stderr)

        # 2. Same version (existing=5 == new=5) -> exit 0
        same_existing = self._write_file("existing-v5.json", json.dumps({"versionCode": 5}))
        r = self._run_cli("--from-manifest", candidate_path, "--check-downgrade-against", same_existing)
        self.assertEqual(r.returncode, 0, msg=r.stderr)

        # 3. Older candidate / downgrade (existing=6 > new=5) -> exit 10
        newer_existing = self._write_file("existing-v6.json", json.dumps({"versionCode": 6}))
        r = self._run_cli("--from-manifest", candidate_path, "--check-downgrade-against", newer_existing)
        self.assertEqual(r.returncode, 10, msg=r.stderr)
        self.assertIn("downgrade", r.stderr.lower())

        # 4. UTF-8 BOM existing manifest with higher versionCode -> exit 10
        bom_existing = self._write_file("existing-bom.json", b"\xef\xbb\xbf" + b'{"versionCode": 9}')
        r = self._run_cli("--from-manifest", candidate_path, "--check-downgrade-against", bom_existing)
        self.assertEqual(r.returncode, 10, msg=r.stderr)

        # 5. Missing existing file -> exit 0
        missing_path = os.path.join(self.tmpdir, "does-not-exist.json")
        r = self._run_cli("--from-manifest", candidate_path, "--check-downgrade-against", missing_path)
        self.assertEqual(r.returncode, 0, msg=r.stderr)

        # 6. Corrupt / malformed existing files -> exit 0 gracefully
        malformed_cases = [
            ("empty.json", b""),
            ("corrupt.json", b"{not-valid-json"),
            ("bad-utf8.json", b"\xff\xfe\xfd"),
            ("array.json", b"[1, 2, 3]"),
            ("missing-vc.json", b'{"id": "usbbridge"}'),
            ("string-vc.json", b'{"versionCode": "99"}'),
            ("bool-vc.json", b'{"versionCode": true}'),
            ("zero-vc.json", b'{"versionCode": 0}'),
            ("neg-vc.json", b'{"versionCode": -3}'),
            ("oversize.json", b"{" + b" " * (MOD.MAX_SINGLE_MANIFEST_BYTES + 10) + b"}"),
        ]
        for fname, raw in malformed_cases:
            p = self._write_file(fname, raw)
            r = self._run_cli("--from-manifest", candidate_path, "--check-downgrade-against", p)
            self.assertEqual(r.returncode, 0, msg=f"case {fname} failed: {r.stderr}")

        # 7. Downgrade check combined directly with generation mode -> writes file & exits 10
        out2 = os.path.join(self.tmpdir, "generated-on-downgrade.json")
        r = self._run_cli(
            "--android-manifest",
            xml_path,
            "--apk",
            apk_path,
            "--tag",
            "v1.5.0",
            "--output",
            out2,
            "--check-downgrade-against",
            newer_existing,
        )
        self.assertEqual(r.returncode, 10, msg=r.stderr)
        self.assertTrue(os.path.isfile(out2))

        # 8. Standalone check against AndroidManifest.xml -> exit 10
        r = self._run_cli(
            "--android-manifest",
            xml_path,
            "--check-downgrade-against",
            newer_existing,
        )
        self.assertEqual(r.returncode, 10, msg=r.stderr)

    def test_invalid_inputs_rejected(self):
        valid_apk = self._write_file("oronix-usbbridge-v1.0.0.apk", b"valid-apk")
        empty_apk = self._write_file("empty.apk", b"")
        out_path = os.path.join(self.tmpdir, "out.json")

        # Missing APK
        r = self._run_cli(
            "--android-manifest", REPO_MANIFEST_PATH,
            "--apk", os.path.join(self.tmpdir, "missing.apk"),
            "--tag", "v1.0.0",
            "--output", out_path,
        )
        self.assertEqual(r.returncode, 1)

        # Empty (0-byte) APK
        r = self._run_cli(
            "--android-manifest", REPO_MANIFEST_PATH,
            "--apk", empty_apk,
            "--tag", "v1.0.0",
            "--output", out_path,
        )
        self.assertEqual(r.returncode, 1)

        # Oversized APK (> MAX_APK_BYTES)
        with mock.patch.object(MOD, "MAX_APK_BYTES", 4):
            with self.assertRaises(ValueError):
                MOD.compute_apk_digest(valid_apk)

        # Bad AndroidManifest variants
        bad_manifests = [
            ("bad-pkg.xml", _make_android_manifest(package="com.evil.fake")),
            ("zero-vc.xml", _make_android_manifest(version_code="0")),
            ("neg-vc.xml", _make_android_manifest(version_code="-2")),
            ("alpha-vc.xml", _make_android_manifest(version_code="abc")),
            ("empty-vn.xml", _make_android_manifest(version_name="")),
            ("ws-vn.xml", _make_android_manifest(version_name=" 1.0.0 ")),
            ("multiline-vn.xml", _make_android_manifest(version_name="1.0.0&#10;2.0.0")),
            ("no-app.xml", _make_android_manifest(include_application=False)),
            ("no-proto.xml", _make_android_manifest(include_protocol_meta=False)),
            ("zero-proto.xml", _make_android_manifest(protocol_version="0")),
            ("dup-proto.xml", _make_android_manifest(duplicate_protocol_meta=True)),
            ("corrupt.xml", "<manifest><unclosed"),
        ]
        for fname, xml_content in bad_manifests:
            xml_path = self._write_file(fname, xml_content)
            r = self._run_cli(
                "--android-manifest", xml_path,
                "--apk", valid_apk,
                "--tag", "v1.0.0",
                "--output", out_path,
            )
            self.assertEqual(r.returncode, 1, msg=f"expected failure for {fname}")

        # Bad tags
        for bad_tag in ("", "v1.0.0/evil", "v1..0", "v1.0.0 beta", "v1.0.0\n", ".."):
            with self.assertRaises(ValueError, msg=f"expected ValueError for tag {bad_tag!r}"):
                MOD.validate_tag(bad_tag)

        # Bad repo URLs
        for bad_url in (
            "http://github.com/Era-Nova/oronix-usbbridge",
            "https://github.com/only-owner",
            "https://github.com/evil-org/oronix-usbbridge",
            "https://evil.example.com/Era-Nova/oronix-usbbridge",
            "https://github.com:443/Era-Nova/oronix-usbbridge",
            "https://user:pass@github.com/Era-Nova/oronix-usbbridge",
            "https://github.com/Era-Nova/oronix-usbbridge?x=1",
            "https://github.com/Era-Nova/oronix-usbbridge#frag",
            "https://github.com/Era-Nova/oronix-usbbridge with-space",
            "https://github.com/Era-Nova/../oronix-usbbridge",
            "https://github.com/Era-Nova/oronix-usbbridge%2fextra",
        ):
            r = self._run_cli(
                "--android-manifest", REPO_MANIFEST_PATH,
                "--apk", valid_apk,
                "--tag", "v1.0.0",
                "--repo-url", bad_url,
                "--output", out_path,
            )
            self.assertEqual(r.returncode, 1, msg=f"expected failure for repo_url {bad_url!r}")

        # Negative minHostVersionCode
        r = self._run_cli(
            "--android-manifest", REPO_MANIFEST_PATH,
            "--apk", valid_apk,
            "--tag", "v1.0.0",
            "--min-host-version-code", "-1",
            "--output", out_path,
        )
        self.assertEqual(r.returncode, 1)

        # Bad summaries (empty, multiline, > 512 chars)
        for bad_summary in ("   ", "line1\nline2", "x" * 513):
            r = self._run_cli(
                "--android-manifest", REPO_MANIFEST_PATH,
                "--apk", valid_apk,
                "--tag", "v1.0.0",
                "--summary-en", bad_summary,
                "--output", out_path,
            )
            self.assertEqual(r.returncode, 1)

        # Bad --now timestamp
        r = self._run_cli(
            "--android-manifest", REPO_MANIFEST_PATH,
            "--apk", valid_apk,
            "--tag", "v1.0.0",
            "--now", "2026-12-26 06:58:58",
            "--output", out_path,
        )
        self.assertEqual(r.returncode, 1)

        # Conflicting or incomplete CLI flags
        self.assertEqual(self._run_cli().returncode, 1)
        self.assertEqual(self._run_cli("--apk", valid_apk).returncode, 1)
        self.assertEqual(self._run_cli("--tag", "v1.0.0").returncode, 1)
        self.assertEqual(
            self._run_cli("--from-manifest", out_path, "--apk", valid_apk, "--tag", "v1.0.0").returncode,
            1,
        )

    def test_validate_manifest_schema_guards(self):
        apk_path = self._write_file("oronix-usbbridge-v1.0.0.apk", b"schema-guard-apk")
        base = MOD.generate_manifest(
            android_manifest_path=REPO_MANIFEST_PATH,
            apk_path=apk_path,
            tag="v1.0.0",
            now_str="2026-12-26T06:58:58Z",
        )
        MOD.validate_manifest(base)

        mutations = [
            {"schemaVersion": 2},
            {"schemaVersion": True},
            {"id": "keybridge"},
            {"packageName": "today.honkai.oronix"},
            {"versionCode": 0},
            {"versionCode": True},
            {"sha256": base["sha256"].upper()},
            {"sha256": "abc123"},
            {"sizeBytes": 0},
            {"sizeBytes": MOD.MAX_APK_BYTES + 1},
            {"apkUrl": "http://github.com/Era-Nova/oronix-usbbridge/releases/download/v1.0.0/a.apk"},
            {"apkUrl": "https://evil.example.com/Era-Nova/oronix-usbbridge/releases/download/v1.0.0/a.apk"},
            {"apkUrl": "https://github.com/evil-org/oronix-usbbridge/releases/download/v1.0.0/a.apk"},
            {"apkUrl": "https://github.com/Era-Nova/oronix-usbbridge/releases/download/v1.0.0/%2e%2e/a.apk"},
            {"releaseUrl": "http://github.com/Era-Nova/oronix-usbbridge/releases/tag/v1.0.0"},
            {"releaseUrl": "https://raw.githubusercontent.com/Era-Nova/oronix-usbbridge/main/README.md"},
            {"releaseUrl": "https://github.com/evil-org/oronix-usbbridge/releases/tag/v1.0.0"},
            {"minHostVersionCode": -1},
            {"minHostVersionCode": False},
            {"protocolVersion": 0},
            {"date": "2026/12/26"},
            {"generatedAt": "2026-12-26T06:58:58+00:00"},
            {"summary": {"en": "ok", "zh-CN": ""}},
        ]
        for patch in mutations:
            broken = dict(base)
            broken.update(patch)
            with self.assertRaises(ValueError, msg=f"expected ValueError for mutation {patch!r}"):
                MOD.validate_manifest(broken)


if __name__ == "__main__":
    unittest.main()
