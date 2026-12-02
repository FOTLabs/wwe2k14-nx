"""Regression checks for regenerating natives from an already processed tree."""
import contextlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import localize_native as native


class ProcessedCodegenTest(unittest.TestCase):
    def test_inline_leaf_call_preserves_register_sync(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            gen = root / "generated"
            gen.mkdir()
            hooks = root / "app/src/cpu/sa2_hot_guest.cpp"
            hooks.parent.mkdir(parents=True)
            hooks.write_text("", encoding="utf-8")
            (gen / "test_recomp.0.cpp").write_text(
                "DEFINE_REX_FUNC(sub_82000000) {\n"
                "\tctx.r5.u64 = ctx.r3.u64;\n"
                "\tREX_INL(sub_82000010)(ctx, base);\n"
                "\tctx.r3.u64 = ctx.r5.u64;\n"
                "}\n"
                "DEFINE_REX_FUNC(sub_82000010) {\n"
                "\tctx.r5.u64 += 1;\n"
                "}\n", encoding="utf-8")
            index = root / "index.json"
            # A pre-fix cache omitted the macro's call edge. Its mtimes still
            # match, so a format version is necessary to discard it.
            index.write_text(json.dumps({
                "gen": str(gen.resolve()),
                "stamp": [["test_recomp.0.cpp", (gen / "test_recomp.0.cpp").stat().st_mtime]],
                "funcs": {},
            }), encoding="utf-8")
            output = root / "native.h"
            with patch.object(native, "ROOT", str(root)), \
                 patch.object(native, "INDEX", str(index)), \
                 patch.object(native, "WRITEBACKS", "all", create=True), \
                 patch.object(native, "_REACH", {}), \
                 contextlib.redirect_stdout(io.StringIO()):
                native.localize("82000000", "test", str(gen), str(output), True)
            text = output.read_text(encoding="utf-8")
            self.assertNotIn("REX_INL(", text)
            self.assertIn("REX_EXTERN(__imp__sub_82000010);", text)
            self.assertIn("ctx.r5 = l_r5; __imp__sub_82000010(ctx, base); l_r5 = ctx.r5;", text)
            self.assertEqual(json.loads(index.read_text())["version"], 2)


if __name__ == "__main__":
    unittest.main()
