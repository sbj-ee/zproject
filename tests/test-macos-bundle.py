#!/usr/bin/env python3
"""Exercise the macOS bundle checker and release secret checks with fake
tools. Runs on Linux and macOS and never launches the app."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SECRETS = [
    "MACOS_CERT_P12_BASE64",
    "MACOS_CERT_PASSWORD",
    "APPLE_TEAM_ID",
    "ASC_KEY_ID",
    "ASC_ISSUER_ID",
    "ASC_KEY_P8_BASE64",
]


class MacosBundleTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="zproject-bundle-test-")
        self.tmp = Path(self.temp.name)
        self.app = self.tmp / "zproject.app"
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        for f in ["MacOS/zproject", "MacOS/zproject-cli",
                  "PlugIns/platforms/libqcocoa.dylib",
                  "PlugIns/tls/libqsecuretransportbackend.dylib"]:
            self.put(f, "MACHO")
        for f in ["Resources/zproject.icns", "Resources/qt.conf", "Info.plist"]:
            self.put(f, "data")
        plist = self.tool("PlistBuddy", "echo ee.sbj.zproject\n")
        self.tool("file", """if /usr/bin/grep -q MACHO "$2" 2>/dev/null; then
  echo 'Mach-O 64-bit executable arm64'
else
  echo 'data'
fi
""")
        self.tool("otool", """if [ "$1" = -L ]; then
  echo "$2:"
  if [ -n "$FAKE_BAD_LINK" ]; then
    printf '\\t/opt/homebrew/lib/libbad.dylib\\n'
  fi
fi
""")
        self.tool("codesign", """if [ "$FAKE_MODE" = developer ]; then
  echo 'CodeDirectory v=20500 size=1 flags=0x10000(runtime) hashes=1+1'
  echo 'TeamIdentifier=ABCDE12345'
else
  echo 'CodeDirectory v=20500 size=1 flags=0x2(adhoc) hashes=1+1'
  echo 'Signature=adhoc'
  echo 'TeamIdentifier=not set'
fi >&2
""")
        source = (ROOT / "tools/macos/check-bundle.sh").read_text()
        self.assertIn("/usr/libexec/PlistBuddy", source)
        self.checker = self.tmp / "check-bundle.sh"
        self.checker.write_text(source.replace("/usr/libexec/PlistBuddy", str(plist)))
        self.env = dict(os.environ,
                        PATH=str(self.bin) + os.pathsep + os.environ["PATH"],
                        FAKE_MODE="adhoc", FAKE_BAD_LINK="")

    def tearDown(self):
        self.temp.cleanup()

    def put(self, name, content):
        p = self.app / "Contents" / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
        p.chmod(0o755)
        return p

    def tool(self, name, body):
        p = self.bin / name
        p.write_text("#!/usr/bin/env bash\n" + body)
        p.chmod(0o755)
        return p

    def run_check(self):
        return subprocess.run(["bash", str(self.checker), str(self.app)],
                              env=self.env, text=True, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT)

    def ok(self):
        p = self.run_check()
        self.assertEqual(p.returncode, 0, p.stdout)

    def bad(self, text):
        p = self.run_check()
        self.assertEqual(p.returncode, 1, p.stdout)
        self.assertIn(text, p.stdout)

    def test_adhoc_bundle(self):
        self.ok()
        self.put("_CodeSignature/CodeResources", "signature")
        self.ok()

    def test_stapled_bundle(self):
        self.env["FAKE_MODE"] = "developer"
        self.put("_CodeSignature/CodeResources", "signature")
        self.put("CodeResources", "notarization ticket")
        self.ok()

    def test_ticket_must_be_regular_file(self):
        ticket = self.app / "Contents/CodeResources"
        ticket.mkdir()
        self.bad("BAD Contents/CodeResources: must be a regular file")
        ticket.rmdir()
        target = self.tmp / "ticket"
        target.write_text("ticket")
        ticket.symlink_to(target)
        self.bad("BAD Contents/CodeResources: must be a regular file")
        ticket.unlink()
        ticket.symlink_to(self.tmp / "missing")
        self.bad("BAD Contents/CodeResources: must be a regular file")

    def test_signature_directory_and_file(self):
        sig = self.app / "Contents/_CodeSignature"
        sig.write_text("not a directory")
        self.bad("BAD Contents/_CodeSignature: must be a directory")
        sig.unlink()
        target = self.tmp / "signature-dir"
        target.mkdir()
        (target / "CodeResources").write_text("signature")
        sig.symlink_to(target, target_is_directory=True)
        self.bad("BAD Contents/_CodeSignature: must be a directory")
        sig.unlink()
        sig.symlink_to(self.tmp / "missing", target_is_directory=True)
        self.bad("BAD Contents/_CodeSignature: must be a directory")
        sig.unlink()
        sig.mkdir()
        self.bad("BAD Contents/_CodeSignature/CodeResources: must be a regular file")
        (sig / "CodeResources").symlink_to(target / "CodeResources")
        self.bad("BAD Contents/_CodeSignature/CodeResources: must be a regular file")

    def test_still_rejects_external_libraries(self):
        self.put("CodeResources", "notarization ticket")
        self.env["FAKE_BAD_LINK"] = "1"
        self.bad("LINK")

    def signing(self, command, missing=()):
        env = {k: v for k, v in os.environ.items() if k not in SECRETS}
        env["RUNNER_TEMP"] = str(self.tmp / "runner")
        Path(env["RUNNER_TEMP"]).mkdir(exist_ok=True)
        for name in SECRETS:
            if name not in missing:
                env[name] = "private-test-value-" + name
        return subprocess.run(
            ["bash", str(ROOT / "tools/macos_sign_notarize.sh"), command],
            env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def test_release_requires_every_secret(self):
        p = self.signing("detect")
        self.assertEqual(p.returncode, 0, p.stdout)
        self.assertNotIn("private-test-value", p.stdout)
        for missing in [[name] for name in SECRETS] + [SECRETS]:
            p = self.signing("detect", missing)
            self.assertEqual(p.returncode, 1, p.stdout)
            self.assertIn("::error::", p.stdout)
            for name in SECRETS:
                if name in missing:
                    self.assertIn(name, p.stdout)
                else:
                    self.assertNotIn(name, p.stdout)
            self.assertNotIn("private-test-value", p.stdout)
        p = self.signing("cleanup")
        self.assertEqual(p.returncode, 0, p.stdout)


if __name__ == "__main__":
    if shutil.which("bash") is None:
        raise SystemExit("bash is required")
    unittest.main()
