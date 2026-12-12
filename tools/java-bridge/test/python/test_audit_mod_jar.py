# SPDX-License-Identifier: GPL-3.0-only AND MIT
"""Source-only unit tests for class-file inventory; not run."""
import importlib.util
import struct
import tempfile
import unittest
import zipfile
from pathlib import Path

MODULE = Path(__file__).resolve().parents[2] / "audit_mod_jar.py"
spec = importlib.util.spec_from_file_location("audit_mod_jar", MODULE)
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)


def cp_utf8(value):
    raw = value.encode("utf-8")
    return b"\x01" + struct.pack(">H", len(raw)) + raw


def sample_class():
    # Minimal constant pool, deliberately not executable bytecode.
    cp = (cp_utf8("net/minecraft/world/level/Level") + b"\x07\x00\x01" +
          cp_utf8("(Lorg/lwjgl/openal/EXTEfx;)V") + b"\x10\x00\x03")
    return b"\xca\xfe\xba\xbe\x00\x00\x00\x3d\x00\x05" + cp


class AuditTest(unittest.TestCase):
    def test_direct_and_descriptor_references(self):
        refs = audit.class_refs(sample_class())
        self.assertIn("net/minecraft/world/level/Level", refs)
        self.assertIn("org/lwjgl/openal/EXTEfx", refs)

    def test_member_signature(self):
        cp = (cp_utf8("net/minecraft/world/level/Level") + b"\x07\x00\x01" +
              cp_utf8("clip") + cp_utf8("(Lnet/minecraft/world/level/ClipContext;)Lnet/minecraft/world/phys/BlockHitResult;") +
              b"\x0c\x00\x03\x00\x04" + b"\x0a\x00\x02\x00\x05")
        data = b"\xca\xfe\xba\xbe\x00\x00\x00\x3d\x00\x07" + cp
        _, members = audit.class_inventory(data)
        self.assertIn(("net/minecraft/world/level/Level", "clip",
                       "(Lnet/minecraft/world/level/ClipContext;)Lnet/minecraft/world/phys/BlockHitResult;",
                       "method"), members)

    def test_truncated_is_rejected(self):
        with self.assertRaises(ValueError):
            audit.class_refs(sample_class()[:-1])

    def test_archive_report_and_partial_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "fake.jar"
            with zipfile.ZipFile(path, "w") as z:
                z.writestr("Example.class", sample_class())
                z.writestr("Broken.class", b"invalid")
            result = audit.audit(path)
            self.assertEqual(result["class_files"], 2)
            self.assertEqual(len(result["class_parse_failures"]), 1)
            self.assertEqual(result["references_by_family"]["minecraft"]
                             ["net.minecraft.world.level.Level"], 1)


if __name__ == "__main__":
    unittest.main()
