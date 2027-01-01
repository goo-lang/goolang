#!/usr/bin/env python3
"""Test of tools/makefiles.py: a part that is absent or not listed must stop the caller."""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))


class Makefiles(unittest.TestCase):
    def run_on(self, makefile, parts):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / "Makefile").write_text(makefile)
            (root / "mk").mkdir()
            for part in parts:
                (root / "mk" / part).write_text("all:\n")
            run = subprocess.run([sys.executable, "-I", os.path.join(HERE, "makefiles.py"), root],
                                 capture_output=True, text=True, check=False)
            return run.returncode, run.stdout.replace(f"{root}/", "").split(), run.stderr

    TWO = "MK_PARTS := \\\n\tmk/b.mk \\\n\tmk/a.mk \\\n\ninclude $(MK_PARTS)\n"

    def test_order_of_the_list(self):
        self.assertEqual(self.run_on(self.TWO, ["a.mk", "b.mk"]),
                         (0, ["Makefile", "mk/b.mk", "mk/a.mk"], ""))

    def test_no_part(self):
        self.assertEqual(self.run_on("all:\n", []), (0, ["Makefile"], ""))

    def test_missing_part(self):
        status, out, message = self.run_on(self.TWO, ["a.mk"])
        self.assertEqual((status, out), (1, []))
        self.assertIn("mk/b.mk", message)

    def test_all_parts_missing(self):
        self.assertEqual(self.run_on(self.TWO, [])[:2], (1, []))

    def test_part_that_is_not_listed(self):
        status, out, message = self.run_on(self.TWO, ["a.mk", "b.mk", "c.mk"])
        self.assertEqual((status, out), (1, []))
        self.assertIn("mk/c.mk", message)


if __name__ == "__main__":
    unittest.main()
