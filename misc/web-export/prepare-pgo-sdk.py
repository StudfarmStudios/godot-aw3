#!/usr/bin/env python3
"""Fix Emscripten's JS spelling of LLVM PGO metadata exports.

LLVM retains COMDAT profile data with names containing a dot and CFG hash.
Emscripten exports these as bare JS identifiers and rejects the link.
Only the JS identifier is escaped; the WASM export, counters, and CFG hashes
remain intact. Ordinary non-PGO symbols are unchanged.

The fix is inserted in front of the tail of tools/shared.py's asmjs_mangle,
which is matched verbatim. Two spellings of that tail are known: Emscripten
4.0.20's and 6.0.12's. Anything else is refused rather than guessed at.
"""

import argparse
import shutil
from pathlib import Path

MARKER = "# AW3: escape LLVM PGO metadata identifiers without changing WASM names."

ESCAPE = (
    "  "
    + MARKER
    + """
  if name.startswith(('__profd_', '__profc_', '__profb_', '__profvp_')):
    name = ''.join(c if c.isascii() and (c.isalnum() or c == '_')
                   else '$%x$' % ord(c) for c in name)
"""
)

# The end of asmjs_mangle, by the Emscripten release it was read from.
KNOWN_TAILS = {
    "4.0.20": "  if is_user_export(name):\n    return '_' + name\n  return name\n",
    "6.0.12": (
        "  if is_internal_symbol(name):\n"
        "    # Don't mangle \"internal\" symbols.\n"
        "    return name\n"
        "  return '_' + name\n"
    ),
}


def patch(text):
    """Return (patched text, release whose asmjs_mangle matched), or (None, None)."""
    matches = [(release, tail) for release, tail in KNOWN_TAILS.items() if text.count(tail) == 1]
    if len(matches) != 1:
        return None, None
    release, tail = matches[0]
    return text.replace(tail, ESCAPE + tail), release


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--emscripten-dir", type=Path, required=True)
    args = parser.parse_args()
    path = args.emscripten_dir / "tools/shared.py"
    text = path.read_text()
    if MARKER in text:
        print("Emscripten PGO identifier fix already present")
        return
    patched, release = patch(text)
    if patched is None:
        parser.error("unexpected Emscripten asmjs_mangle implementation; inspect this SDK before patching")
    backup = path.with_name(path.name + ".aw3-pgo-original")
    if backup.exists():
        parser.error(f"backup already exists at {backup}; inspect before applying again")
    shutil.copy2(path, backup)
    path.write_text(patched)
    print(f"Applied PGO identifier fix (asmjs_mangle as in Emscripten {release}); original saved at {backup}")


if __name__ == "__main__":
    main()
