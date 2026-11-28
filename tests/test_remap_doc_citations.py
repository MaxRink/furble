"""Tests for the doc citation remapper.

Each test copies one small git repository built once per class, commits a doc
that cites its source, edits the source, and checks what the remapper writes
and reports.
"""

from pathlib import Path
import contextlib
import io
import json
import os
import shutil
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
GIT_ENV = {**os.environ, "GIT_EDITOR": "true", "GIT_CONFIG_NOSYSTEM": "1"}


def git(root: Path, *arguments: str) -> str:
    return subprocess.run(["git", "-C", str(root), *arguments], check=True,
                          capture_output=True, text=True, env=GIT_ENV).stdout


class RemapTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.template_dir = tempfile.TemporaryDirectory()
        cls.template = Path(cls.template_dir.name) / "repo"
        cls.template.mkdir()
        git(cls.template, "init", "-q", "-b", "master")
        for key, value in (("user.email", "test@example.com"), ("user.name", "Test"),
                           ("commit.gpgsign", "false"), ("core.hooksPath", "/dev/null")):
            git(cls.template, "config", key, value)
        for path in ("src/a.cpp", "src/b.cpp"):
            target = cls.template / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(SOURCE, encoding="utf-8")
        git(cls.template, "add", "-A")
        git(cls.template, "commit", "-q", "-m", "source")

    @classmethod
    def tearDownClass(cls) -> None:
        cls.template_dir.cleanup()

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name) / "repo"
        shutil.copytree(self.template, self.root, symlinks=True)

    def tearDown(self) -> None:
        self.temp.cleanup()

    def git(self, *arguments: str) -> str:
        return git(self.root, *arguments)

    def write(self, path: str, text: str) -> None:
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")

    def read(self, path: str) -> str:
        return (self.root / path).read_text(encoding="utf-8")

    def commit(self, message: str = "snapshot") -> None:
        self.git("add", "-A")
        self.git("commit", "-q", "-m", message)

    def edit_lines(self, path: str, edit) -> None:
        lines = self.read(path).splitlines(keepends=True)
        edit(lines)
        self.write(path, "".join(lines))

    def insert_top(self, count: int, path: str = "src/a.cpp") -> None:
        self.edit_lines(path, lambda lines: lines.__setitem__(slice(0, 0), ["// new\n"] * count))

    def run_remap(self, *extra: str, base: str = "HEAD") -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            status = remap.main(["--root", str(self.root), "--from", base, *extra])
        return status, out.getvalue()

    def test_insertion_before_a_citation_moves_it(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5` and `src/a.cpp:8-10`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.insert(2, "// new\n// new\n"))
        status, _ = self.run_remap()
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:7` and `src/a.cpp:10-12`.\n")

    def test_insertion_at_line_zero_and_at_eof(self) -> None:
        self.write("doc.md", "First `src/a.cpp:1`, last `src/a.cpp:18-20`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.extend(["// tail\n"] * 2))
        self.insert_top(1)
        self.assertEqual(self.run_remap()[0], 0)
        self.assertEqual(self.read("doc.md"), "First `src/a.cpp:2`, last `src/a.cpp:19-21`.\n")

    def test_pure_deletion_above_a_citation(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.edit_lines("src/a.cpp", lambda lines: lines.__delitem__(slice(1, 3)))
        self.assertEqual(self.run_remap()[0], 0)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:3`.\n")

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

    def test_range_with_a_deleted_endpoint_snaps(self) -> None:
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
        self.assertIn("NOTE doc.md:1: src/a.cpp:4-8 -> src/a.cpp:6-10: deleted endpoint", output)
        self.assertIn("src/a.cpp:12-13: every line of the range was deleted", output)
        lines = self.read("src/a.cpp").splitlines()
        self.assertEqual((lines[5], lines[9]), ("// line 5", "// line 8"))

    def test_range_endpoint_in_an_edited_hunk_keeps_the_hunk(self) -> None:
        self.write("doc.md", "Range `src/a.cpp:4-8`.\n")
        self.commit()

        def edit(lines: list[str]) -> None:
            lines[7:8] = ["// eight a\n", "// eight b\n"]  # line 8 replaced by two
            lines[3:4] = ["// four\n"]                     # line 4 replaced by one

        self.edit_lines("src/a.cpp", edit)
        status, output = self.run_remap()
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), "Range `src/a.cpp:4-9`.\n")
        self.assertIn("endpoint in an edited hunk, mapped to the hunk's new side", output)

    def test_citation_past_the_end_at_from_is_reported(self) -> None:
        self.write("doc.md", "See `src/a.cpp:25` and `src/a.cpp:19-22`.\n")
        self.commit()
        self.insert_top(5)
        status, output = self.run_remap()
        self.assertEqual(status, 1)
        self.assertIn("src/a.cpp:25: past the end of the file at HEAD (20 lines)", output)
        self.assertIn("src/a.cpp:19-22: past the end", output)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:25` and `src/a.cpp:19-22`.\n")

    def test_citation_into_an_untouched_file_is_left_alone(self) -> None:
        self.write("doc.md", "See `src/b.cpp:5` and `src/a.cpp:5`.\n")
        self.commit()
        self.insert_top(1)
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
        self.insert_top(1)
        self.run_remap()
        first = self.read("doc.md")
        self.assertEqual(first, "See `src/a.cpp:6`, `:10`.\n")
        status, output = self.run_remap()
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), first)
        self.assertIn("remapped 0 in 0 files", output)
        self.assertIn("2 already in place", output)

    def test_iterative_remap_after_more_edits_fails_loudly(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.insert_top(2)
        self.assertEqual(self.run_remap()[0], 0)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:7`.\n")
        self.insert_top(3)
        status, output = self.run_remap()
        self.assertEqual(status, 1)
        self.assertIn("it cited src/a.cpp:5 then, the map gives src/a.cpp:10, "
                      "and it holds neither", output)
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:7`.\n")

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
                             "| `src/a.cpp:2` |\n| `:6` |\n"
                             "Then `src/a.cpp:3`, see `include/b.h`, and `:8`.\n")
        self.commit()
        self.insert_top(1)
        self.run_remap()
        self.assertEqual(self.read("doc.md"), "Lines `src/a.cpp:6` to `:8`, and\n"
                                              "wrapped `:10`; `plans/x.md:3`, `:4`.\n\n"
                                              "New paragraph `:5`.\n"
                                              "| `src/a.cpp:3` |\n| `:6` |\n"
                                              "Then `src/a.cpp:4`, see `include/b.h`, and `:8`.\n")

    def test_doc_line_added_since_from_is_reported_and_left_alone(self) -> None:
        self.write("doc.md", "Old `src/a.cpp:5`.\n")
        self.commit()
        self.insert_top(1)
        self.write("doc.md", "Old `src/a.cpp:5`.\nNew `src/a.cpp:6`.\n")
        status, output = self.run_remap()
        self.assertEqual(status, 0)
        self.assertEqual(self.read("doc.md"), "Old `src/a.cpp:6`.\nNew `src/a.cpp:6`.\n")
        self.assertIn("SKIP doc.md:2: src/a.cpp:6: doc line added or reworded", output)

    def test_doc_names_with_spaces_and_non_ascii(self) -> None:
        for name in ("my notes.md", "notes-ü.md"):
            self.write(name, "Old `src/a.cpp:5`.\n")
        self.commit()
        self.insert_top(1)
        for name in ("my notes.md", "notes-ü.md"):
            self.write(name, "Old `src/a.cpp:5`.\nNew `src/a.cpp:6`.\n")
        self.run_remap()
        for name in ("my notes.md", "notes-ü.md"):
            self.assertEqual(self.read(name), "Old `src/a.cpp:6`.\nNew `src/a.cpp:6`.\n")

    def test_invalid_utf8_doc_is_never_written(self) -> None:
        raw = b"See `src/a.cpp:5`. \xff\n"
        (self.root / "doc.md").write_bytes(raw)
        self.commit()
        self.insert_top(1)
        status, output = self.run_remap()
        self.assertIn("SKIP doc.md: not valid UTF-8", output)
        self.assertEqual((self.root / "doc.md").read_bytes(), raw)

    def test_allow_listed_citation_is_left_alone(self) -> None:
        self.write("tools/doc_citations.json", json.dumps({"allow": [
            {"doc": "doc.md", "citation": "src/a.cpp:5", "reason": "approximate"}]}))
        self.write("doc.md", "See `src/a.cpp:5` and `src/a.cpp:9`.\n")
        self.commit()
        self.insert_top(1)
        _, output = self.run_remap()
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:5` and `src/a.cpp:10`.\n")
        self.assertIn("on the allow list", output)

    def test_check_mode_writes_nothing_and_fails(self) -> None:
        self.write("doc.md", "See `src/a.cpp:5`.\n")
        self.commit()
        self.insert_top(1)
        self.commit()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = remap.main(["--root", str(self.root), "--check",
                                 "--from", "HEAD~1", "--to", "HEAD"])
        self.assertEqual(status, 1)
        self.assertIn("WOULD doc.md:1: src/a.cpp:5 -> src/a.cpp:6", out.getvalue())
        self.assertEqual(self.read("doc.md"), "See `src/a.cpp:5`.\n")

    def test_two_step_rebase_recipe(self) -> None:
        # Base O: one doc line cites line 18.
        self.write("doc.md", "Shared `src/a.cpp:18`.\n")
        self.commit("base")
        self.git("switch", "-q", "-c", "branch")
        # The branch inserts two lines at the top, remaps, and adds a plan.
        self.insert_top(2)
        self.assertEqual(self.run_remap()[0], 0)
        self.write("plan.md", "Branch `src/a.cpp:20`.\n")
        self.commit("branch")
        # Master inserts three lines after line 12 and remaps its own doc.
        self.git("switch", "-q", "master")
        self.edit_lines("src/a.cpp", lambda lines: lines.__setitem__(slice(12, 12),
                                                                    ["// m\n"] * 3))
        self.assertEqual(self.run_remap()[0], 0)
        self.assertEqual(self.read("doc.md"), "Shared `src/a.cpp:21`.\n")
        self.commit("master")
        # The rebase conflicts on the doc line; take the new base's side.
        self.git("switch", "-q", "branch")
        rebase = subprocess.run(["git", "-C", str(self.root), "rebase", "-q", "master"],
                                capture_output=True, text=True, env=GIT_ENV)
        self.assertNotEqual(rebase.returncode, 0)
        self.git("checkout", "--ours", "doc.md")
        self.git("add", "doc.md")
        self.git("-c", "core.editor=true", "rebase", "--continue")
        base = self.git("merge-base", "HEAD", "master").strip()
        first, output = self.run_remap("--to", "HEAD", base=base)
        self.assertEqual(first, 0, output)
        second, output = self.run_remap("--to", "HEAD", base="ORIG_HEAD")
        self.assertEqual(second, 0, output)
        # Line 18 sits under two branch lines and three master lines.
        self.assertEqual(self.read("src/a.cpp").splitlines()[22], "// line 18")
        self.assertEqual(self.read("doc.md"), "Shared `src/a.cpp:23`.\n")
        self.assertEqual(self.read("plan.md"), "Branch `src/a.cpp:23`.\n")


if __name__ == "__main__":
    unittest.main()
