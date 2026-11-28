"""Tests for the doc citation remapper.

Each test builds a small git repository, commits a source file and a doc that
cites it, edits the source, and checks what the remapper writes and reports.
"""

from pathlib import Path
import contextlib
import io
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import check_doc_citations as gate  # noqa: E402
import remap_doc_citations as remap  # noqa: E402

# Twenty numbered lines, so line N reads "line N" until an edit moves it.
SOURCE = "".join(f"// line {number}\n" for number in range(1, 21))


class RemapTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.git("init", "-q")
        self.git("config", "user.email", "test@example.com")
        self.git("config", "user.name", "Test")
        self.git("config", "commit.gpgsign", "false")
        self.write("src/a.cpp", SOURCE)
        self.write("src/b.cpp", SOURCE)

    def tearDown(self) -> None:
        self.temp.cleanup()

    def git(self, *arguments: str) -> str:
        return subprocess.run(["git", "-C", str(self.root), *arguments], check=True,
                              capture_output=True, text=True).stdout

    def write(self, path: str, text: str) -> None:
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")

    def read(self, path: str) -> str:
        return (self.root / path).read_text(encoding="utf-8")

    def commit(self) -> None:
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "snapshot")

    def edit_lines(self, path: str, edit) -> None:
        lines = self.read(path).splitlines(keepends=True)
        edit(lines)
        self.write(path, "".join(lines))

    def run_remap(self, *extra: str) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            status = remap.main(["--root", str(self.root), "--from", "HEAD", *extra])
        return status, out.getvalue()

    def test_insertion_before_a_citation_moves_it(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5` and `src/a.cpp:8-10`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(2, "// new\n// new\n"))
        status, _ = self.run_remap()
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:7` and `src/a.cpp:10-12`.\n")

    def test_deleted_cited_line_is_reported_not_rewritten(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.pop(4))
        status, output = self.run_remap()
        self.assertEqual(status, 1)
        self.assertIn("FAIL doc.md:1: src/a.cpp:5: cited line deleted", output)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:5`.\n")

    def test_edited_cited_line_names_its_replacement(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.__setitem__(4, "// edited\n"))
        status, output = self.run_remap()
        self.assertEqual(status, 1)
        self.assertIn("replaced by line 5", output)

    def test_range_spanning_an_edit(self) -> None:
        self.write("doc.md", "Range `src/a.cpp:4-8`, gone `src/a.cpp:12-13`.\n")
        self.commit()

        def edit(lines: list[str]) -> None:
            del lines[11:13]             # lines 12 and 13: the whole second range
            lines.insert(5, "// new\n")  # inside the first range, after line 5
            del lines[3]                 # line 4: the first range's start
            lines[0:0] = ["// a\n", "// b\n"]

        self.edit_lines("src/a.cpp", edit)
        status, output = self.run_remap()
        self.assertEqual(status, 1)
        # Line 5 is the first survivor and lands on 6; line 8 lands on 10.
        self.assertEqual(self.read("doc.md"),
                         "Range `src/a.cpp:6-10`, gone `src/a.cpp:12-13`.\n")
        self.assertIn("NOTE doc.md:1: src/a.cpp:4-8 -> src/a.cpp:6-10", output)
        self.assertIn("src/a.cpp:12-13: every line of the range was deleted", output)
        lines = self.read("src/a.cpp").splitlines()
        self.assertEqual((lines[5], lines[9]), ("// line 5", "// line 8"))

    def test_snapped_range_moves_with_an_insertion_above(self) -> None:
        self.write("doc.md", "Range `src/a.cpp:10-12`.\n")
        self.commit()

        def edit(lines: list[str]) -> None:
            del lines[9]                      # line 10
            lines.insert(0, "// a\n// b\n// c\n")

        self.edit_lines("src/a.cpp", edit)
        self.assertEqual(self.run_remap()[0], 0)
        # Line 11 is the first survivor; three lines above and one removed.
        self.assertEqual(self.read("doc.md"), "Range `src/a.cpp:13-14`.\n")

    def test_citation_into_an_untouched_file_is_left_alone(self) -> None:
        self.write("doc.md", "See `src/b.cpp:5` and `src/a.cpp:5`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(0, "// new\n"))
        self.run_remap()
        self.assertEqual(self.read("doc.md"), "See `src/b.cpp:5` and `src/a.cpp:6`.\n")

    def test_renamed_file_is_reported_not_rewritten(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.git("mv", "src/a.cpp", "src/c.cpp")
        status, output = self.run_remap()
        self.assertEqual(status, 1)
        self.assertIn("cited file renamed to src/c.cpp, not rewritten", output)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:5`.\n")

    def test_second_run_changes_nothing(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`, `:9`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(0, "// new\n"))
        self.run_remap()
        first = self.read("doc.md")
        self.assertEqual(first, "See `src/a.cpp:6`, `:10`.\n")
        status, output = self.run_remap()
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), first)
        self.assertIn("remapped 0 in 0 files", output)

    def test_symbol_citation_still_names_its_symbol(self) -> None:
        # Code filler, because the gate counts a comment block above a
        # definition as part of it.
        source = [f"int v{number};\n" for number in range(1, 21)]
        source[9:12] = ["void startScan(void) {\n", "  run();\n", "}\n"]
        self.write("src/a.cpp", "".join(source))
        self.write("doc.md", "The scan starts in `startScan()` (`src/a.cpp:10`).\n")
        self.commit()
        self.edit_lines("src/a.cpp",
                        lambda lines: lines.__setitem__(slice(0, 0), ["int a;\n"] * 6))
        errors, _ = gate.check(self.root)
        self.assertTrue(errors, "the gate should see the drift before the remap")
        self.run_remap()
        self.assertIn("`src/a.cpp:16`", self.read("doc.md"))
        errors, totals = gate.check(self.root)
        self.assertEqual(errors, [])
        self.assertEqual(totals["symbols"], 1)

    def test_continuations_follow_their_path(self) -> None:
        self.write("doc.md", "Lines `src/a.cpp:5` to `:7`, and\n"
                             "wrapped `:9`; `plans/x.md:3`, `:4`.\n\n"
                             "New paragraph `:5`.\n"
                             "| `src/a.cpp:2` |\n| `:6` |\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(0, "// new\n"))
        self.run_remap()
        self.assertEqual(self.read("doc.md"), "Lines `src/a.cpp:6` to `:8`, and\n"
                                              "wrapped `:10`; `plans/x.md:3`, `:4`.\n\n"
                                              "New paragraph `:5`.\n"
                                              "| `src/a.cpp:3` |\n| `:6` |\n")

    def test_doc_line_edited_since_from_is_left_alone(self) -> None:
        self.write("doc.md", "Old `src/a.cpp:5`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(0, "// new\n"))
        self.write("doc.md", "Old `src/a.cpp:5`.\nNew `src/a.cpp:6`.\n")
        status, output = self.run_remap("--verbose")
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), "Old `src/a.cpp:6`.\nNew `src/a.cpp:6`.\n")
        self.assertIn("SKIP doc.md:2", output)

    def test_check_mode_writes_nothing_and_fails(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(0, "// new\n"))
        self.commit()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = remap.main(["--root", str(self.root), "--check",
                                 "--from", "HEAD~1", "--to", "HEAD"])
        self.assertEqual(status, 1)
        self.assertIn("WOULD doc.md:1: src/a.cpp:5 -> src/a.cpp:6", out.getvalue())
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:5`.\n")


if __name__ == "__main__":
    unittest.main()
