import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("prepare-pgo-sdk.py")
spec = importlib.util.spec_from_file_location("prepare_pgo_sdk", SCRIPT)
assert spec is not None and spec.loader is not None
sdk_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sdk_module)

# asmjs_mangle as Emscripten 4.0.20 and 6.0.12 spell it in tools/shared.py.
MANGLE_4_0_20 = '''def is_user_export(name):
  return name not in ('__indirect_function_table', 'memory')


def asmjs_mangle(name):
  """Mangle a name the way asm.js/JSBackend globals are mangled."""
  if name == '__main_argc_argv':
    name = 'main'
  if is_user_export(name):
    return '_' + name
  return name
'''

MANGLE_6_0_12 = '''def is_internal_symbol(name):
  return name.startswith('__em_')


def asmjs_mangle(name):
  """Mangle a name the way asm.js/JSBackend globals are mangled."""
  if name == '__main_argc_argv':
    name = 'main'
  if is_internal_symbol(name):
    # Don't mangle "internal" symbols.
    return name
  return '_' + name
'''


def mangle(source):
    scope = {}
    exec(source, scope)
    return scope["asmjs_mangle"]


class PatchedMangle(unittest.TestCase):
    def check(self, source, release):
        original = mangle(source)
        patched_source, matched = sdk_module.patch(source)
        self.assertEqual(matched, release)
        patched = mangle(patched_source)
        # Ordinary symbols keep the spelling the unpatched SDK gives them.
        for name in ("main", "__main_argc_argv", "godot_web_main", "_ZN4Node5readyEv", "memory", "__em_js__x"):
            self.assertEqual(patched(name), original(name), name)
        # Profile metadata becomes a valid JS identifier, and distinct symbols stay distinct.
        dotted = patched("__profd_Game_Update.llvm.1234")
        self.assertRegex(dotted, r"^[A-Za-z_$][A-Za-z0-9_$]*$")
        self.assertIn("$2e$", dotted)
        self.assertNotEqual(dotted, patched("__profd_Game_Update_llvm.1234"))
        self.assertEqual(patched("__profc_plain"), original("__profc_plain"))

    def test_emscripten_4_0_20(self):
        self.check(MANGLE_4_0_20, "4.0.20")

    def test_emscripten_6_0_12(self):
        self.check(MANGLE_6_0_12, "6.0.12")

    def test_unknown_implementation_is_refused(self):
        self.assertEqual(sdk_module.patch("def asmjs_mangle(name):\n  return '_' + name\n"), (None, None))

    def test_ambiguous_implementation_is_refused(self):
        self.assertEqual(sdk_module.patch(MANGLE_6_0_12 + MANGLE_6_0_12.replace("asmjs_mangle", "other")), (None, None))


class CommandLine(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.sdk = Path(self.temporary.name)
        (self.sdk / "tools").mkdir()
        self.shared = self.sdk / "tools" / "shared.py"

    def run_script(self):
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--emscripten-dir", str(self.sdk)], capture_output=True, text=True
        )

    def test_applies_once_and_keeps_the_original(self):
        self.shared.write_text(MANGLE_6_0_12)
        first = self.run_script()
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertIn("6.0.12", first.stdout)
        self.assertEqual((self.sdk / "tools" / "shared.py.aw3-pgo-original").read_text(), MANGLE_6_0_12)
        patched = self.shared.read_text()
        self.assertIn(sdk_module.MARKER, patched)
        second = self.run_script()
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("already present", second.stdout)
        self.assertEqual(self.shared.read_text(), patched)

    def test_unknown_sdk_is_left_untouched(self):
        unknown = "def asmjs_mangle(name):\n  return '_' + name\n"
        self.shared.write_text(unknown)
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.shared.read_text(), unknown)
        self.assertFalse((self.sdk / "tools" / "shared.py.aw3-pgo-original").exists())


if __name__ == "__main__":
    unittest.main()
