#!/usr/bin/env python3
"""Move `file:line` citations in the Markdown docs through a source diff.

An insertion above a cited line moves every citation below it. This tool reads
`git diff -U0 FROM TO` for each cited file that changed and rewrites the line
numbers so each citation points at the same code in TO. It reads citations and
scans documents exactly as `tools/check_doc_citations.py` does, by importing it.

The frame rule. A citation on a Markdown line that is unchanged since FROM is
taken to be correct against FROM and is moved. A line edited since FROM is
paired with its FROM side when the two differ only in citation numbers. Each
citation on it is then one of three cases:

* it still holds the FROM number, so it is moved;
* it already holds the mapped number, so it is left alone, which is what makes
  a second run a no-op;
* it holds neither, so it is reported and the run fails. That is the shape of a
  second run after more source edits: the first run's numbers belong to no
  revision the tool can see.

A line added since FROM, or edited in its prose, is taken to be written against
TO and is left alone. It is listed when the map would move it.

What it does:

* A single line maps through the hunks. A deleted or replaced line cannot be
  mapped and is reported with the lines that replaced it.
* A range maps its endpoints. An endpoint inside a replaced hunk maps to the
  hunk's new side, its first line for a start and its last line for an end. A
  deleted endpoint snaps to the nearest surviving line inside the range. A
  range with no surviving line is reported, and so is a citation past the end
  of its file at FROM, which was not written against FROM.
* A citation into a file that did not change, an external tree or a bare
  filename is left alone, and so is one on the gate's allow list.
* A citation into a file renamed or deleted between FROM and TO is reported and
  never rewritten.
* A continuation, a code span that is only `:12` or `:12-34`, takes the path of
  the citation before it in the same paragraph or table row. The gate does not
  read continuations, but their numbers move with the file all the same. A
  `name:12` that is not a citation, such as `plans/98:240`, and any other code
  span that looks like a path end the carry.

It rewrites line numbers only, never paths or prose, so a document the same diff
edits is safe to process. A document that is not valid UTF-8 is reported and
never written. Run `tools/check_doc_citations.py` afterwards; the symbol check
catches what a line map cannot see.

Usage:
  python3 tools/remap_doc_citations.py --from "$(git merge-base HEAD origin/master)"
  # After a rebase: the new base's lines first, then the branch's.
  python3 tools/remap_doc_citations.py --from "$(git merge-base HEAD origin/master)" --to HEAD
  python3 tools/remap_doc_citations.py --from ORIG_HEAD --to HEAD
  python3 tools/remap_doc_citations.py --check --from origin/master --to HEAD

Exit status is 0 when nothing needed a human, 1 when `--check` would change a
citation or any citation could not be mapped, and 2 for an invalid invocation.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_doc_citations as gate  # noqa: E402
from check_doc_citations import CITATION, CODE_SPAN, Corpus, InvocationError, run_git  # noqa: E402

# A continuation: a code span that is only `:12` or `:12-34`.
CONTINUATION = re.compile(r"(?<=`):(?P<start>\d+)(?:[-\u2013](?P<end>\d+))?(?=`)")
CONTINUATION_SPAN = re.compile(r":\d+(?:[-\u2013]\d+)?")
# Any `name:12` that is not a citation, such as a Markdown file or `plans/98:240`.
# It names a file the tool does not map, so it ends the carried path.
ANCHOR = re.compile(r"(?<![\w./-])[A-Za-z0-9_.-]*[./][A-Za-z0-9_./-]*:\d+")
HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
# Lines as git counts them: split on \n only.
LINE = re.compile(r"[^\n]*\n|[^\n]+\Z")
# Pin the diff shape against user configuration such as diff.noprefix.
GIT = ["-c", "core.quotepath=off"]
DIFF = [*GIT, "diff", "-U0", "--no-color", "--no-ext-diff", "--no-textconv",
        "--no-renames", "--src-prefix=a/", "--dst-prefix=b/"]

Hunk = tuple[int, int, int, int]


def revisions(base: str, head: str | None) -> list[str]:
    return [base] if head is None else [base, head]


def hunks_by_file(root: Path, revs: list[str], paths: list[str]) -> dict[str, list[Hunk]]:
    """The `-U0` hunks of each path, keyed by its new-side path."""
    found: dict[str, list[Hunk]] = {path: [] for path in paths}
    if not paths:
        return found
    current: list[Hunk] | None = None
    for line in run_git(root, [*DIFF, *revs, "--", *paths]).splitlines():
        if line.startswith("+++ "):
            # Git ends the header with a tab when the path holds a space.
            path = line[6:].rstrip("\t")
            current = found.setdefault(path, []) if line.startswith("+++ b/") else None
            continue
        match = HUNK.match(line)
        if match and current is not None:
            a, b, c, d = match.groups()
            current.append((int(a), 1 if b is None else int(b),
                            int(c), 1 if d is None else int(d)))
    return found


def locate(hunks: list[Hunk], line: int) -> tuple[int | None, Hunk | None]:
    """The new number of old *line*, or None and the hunk that removed it."""
    delta = 0
    for hunk in hunks:
        a, b, _, d = hunk
        if b == 0:
            # A pure insertion sits after old line a.
            if line <= a:
                break
        else:
            if line < a:
                break
            if line < a + b:
                return None, hunk
        delta += d - b
    return line + delta, None


def endpoint(hunks: list[Hunk], line: int, limit: int, step: int) -> tuple[int | None, str]:
    """Map a range endpoint, walking toward *limit* past deleted lines."""
    note = ""
    while (line - limit) * step <= 0:
        new, hunk = locate(hunks, line)
        if new is not None:
            return new, note
        a, b, c, d = hunk
        if d:
            return (c if step > 0 else c + d - 1), "edited"
        note = "snapped"
        line = a + b if step > 0 else a - 1
    return None, note


def map_span(hunks: list[Hunk], start: int, end: int | None) -> tuple[int, int | None, str] | str:
    """The mapped (start, end, note), or the reason it cannot be mapped."""
    if end is None:
        new, hunk = locate(hunks, start)
        if new is not None:
            return new, None, ""
        _, _, c, d = hunk
        if d == 0:
            return "cited line deleted"
        replaced = str(c) if d == 1 else f"{c}-{c + d - 1}"
        return f"cited line deleted or edited; it was replaced by line {replaced}"
    if end < start:
        return "range runs backwards"
    first, head_note = endpoint(hunks, start, end, 1)
    last, tail_note = endpoint(hunks, end, start, -1)
    if first is None or last is None or first > last:
        return "every line of the range was deleted"
    return first, last, "edited" if "edited" in (head_note, tail_note) else head_note or tail_note


def edited_lines(hunks: list[Hunk]) -> set[int]:
    """New-side line numbers a diff added or replaced."""
    return {number for _, _, c, d in hunks for number in range(c, c + d)}


def changed_files(root: Path, revs: list[str]) -> tuple[set[str], dict[str, str]]:
    """Paths modified in place, and renamed or deleted paths with what happened."""
    modified: set[str] = set()
    gone: dict[str, str] = {}
    shown = run_git(root, [*GIT, "diff", "--name-status", "-M", "--no-color", *revs])
    for line in shown.splitlines():
        fields = line.split("\t")
        status = fields[0][:1]
        if status == "M":
            modified.add(fields[1])
        elif status == "R":
            gone[fields[1]] = f"renamed to {fields[2]}"
        elif status == "D":
            gone[fields[1]] = "deleted"
    return modified, gone


def numbered(line: str) -> list[re.Match]:
    """Every citation and continuation on *line*, in order."""
    return sorted([*CITATION.finditer(line), *CONTINUATION.finditer(line)],
                  key=lambda match: match.start())


def masked(line: str) -> str:
    """*line* with its citation numbers blanked, to pair an edit with its old side."""
    out: list[str] = []
    last = 0
    for match in numbered(line):
        for group in ("start", "end"):
            if match.group(group) is not None:
                out.append(line[last:match.start(group)] + "#")
                last = match.end(group)
    return "".join(out) + line[last:].rstrip("\r\n")


def numbers(match: re.Match) -> tuple[int, int | None]:
    end = match.group("end")
    return int(match.group("start")), None if end is None else int(end)


def spelled(match: re.Match, line: str, start: int, end: int | None) -> str:
    """*match* rewritten with new numbers, its spacing and dash kept."""
    text = line[match.start():match.start("start")] + str(start)
    if end is not None:
        text += line[match.end("start"):match.start("end")] + str(end)
    return text


def paths_on(line: str, carried: str | None) -> tuple[list[str | None], str | None]:
    """The path each numbered match on *line* cites, and the carry after it."""
    events = sorted([*numbered(line), *ANCHOR.finditer(line), *CODE_SPAN.finditer(line)],
                    key=lambda match: match.start())
    paths: list[str | None] = []
    for match in events:
        if match.re is ANCHOR:
            if CITATION.match(line, match.start()) is None:
                carried = None
        elif match.re is CODE_SPAN:
            body = match.group(1)
            if (not CONTINUATION_SPAN.fullmatch(body) and CITATION.search(body) is None
                    and gate.PATHISH.search(body)):
                carried = None
        else:
            if match.re is CITATION:
                carried = gate.normalized(match.group("path"))
            paths.append(carried)
    return paths, carried


def old_sides(old: list[str], new: list[str], hunks: list[Hunk]) -> dict[int, str]:
    """Edited new lines paired with the old line they differ from only in numbers."""
    paired: dict[int, str] = {}
    for a, b, c, d in hunks:
        candidates = [(masked(old[n - 1]), old[n - 1]) for n in range(a, a + b) if n <= len(old)]
        cursor = 0
        for number in range(c, min(c + d, len(new) + 1)):
            key = masked(new[number - 1])
            for index in range(cursor, len(candidates)):
                if candidates[index][0] == key:
                    paired[number] = candidates[index][1]
                    cursor = index + 1
                    break
    return paired


def show(root: Path, rev: str, path: str) -> str:
    result = subprocess.run(["git", "-C", str(root), "show", f"{rev}:{path}"],
                            capture_output=True)
    return result.stdout.decode("utf-8", "replace") if result.returncode == 0 else ""


def remap(root: Path, base: str, head: str | None,
          write: bool) -> tuple[list[str], dict[str, int]]:
    """Remap every citation; return the report lines and the counters."""
    revs = revisions(base, head)
    corpus = Corpus(root)
    allowed = {(entry["doc"], entry["citation"]) for entry in corpus.allowed}
    modified, gone = changed_files(root, revs)
    cited = {gate.normalized(c.path) for doc in corpus.docs
             for c in gate.citations_in(doc, corpus.document(doc))}
    maps = hunks_by_file(root, revs, sorted(cited & modified))
    # A citation past the end of its file at FROM was not written against FROM.
    lengths = {path: len(LINE.findall(show(root, base, path))) for path in maps}
    # Docs are always compared with the working tree, because that is what is
    # rewritten. A doc absent at FROM is entirely new.
    at_base = set(run_git(root, [*GIT, "ls-tree", "-r", "--name-only", base]).splitlines())
    doc_edits = hunks_by_file(root, [base], [d for d in corpus.docs if d in at_base])

    totals = {"remapped": 0, "unchanged": 0, "snapped": 0, "edited": 0,
              "skipped": 0, "unmapped": 0, "docs": 0}
    report: list[str] = []
    for doc in corpus.docs:
        try:
            with open(root / doc, encoding="utf-8", newline="") as handle:
                text = handle.read()
        except UnicodeDecodeError:
            totals["skipped"] += 1
            report.append(f"SKIP {doc}: not valid UTF-8, never rewritten")
            continue
        lines = LINE.findall(text)
        if doc in at_base:
            hunks = doc_edits.get(doc, [])
            fresh = edited_lines(hunks)
            paired = (old_sides(LINE.findall(show(root, base, doc)), lines, hunks)
                      if hunks else {})
        else:
            fresh, paired = set(range(1, len(lines) + 1)), {}
        touched = False
        carried: str | None = None
        for number, line in enumerate(lines, start=1):
            # A paragraph carries its path across wrapped lines. A blank line
            # ends it, and each table row stands alone.
            if not line.strip() or line.lstrip().startswith("|"):
                carried = None
            matches = numbered(line)
            paths, carried = paths_on(line, carried)
            old_matches = numbered(paired[number]) if number in paired else None
            pieces: list[str] = []
            last = 0
            for index, (match, path) in enumerate(zip(matches, paths)):
                if path is None or "/" not in path:
                    continue  # No carried path, or a bare filename the gate skips.
                old = match.group(0)
                shown = old if match.re is CITATION else f"{path} {old}"
                where = f"{doc}:{number}: {shown}"
                if path in gone:
                    totals["unmapped"] += 1
                    report.append(f"FAIL {where}: cited file {gone[path]}, not rewritten")
                    continue
                if path not in maps:
                    continue
                current = numbers(match)
                if match.re is CITATION and (doc, gate.Citation(
                        doc, number, 0, match.group("path"), *current).text) in allowed:
                    totals["skipped"] += 1
                    report.append(f"SKIP {where}: on the allow list, left alone")
                    continue
                source = current
                if number in fresh:
                    if old_matches is None:
                        result = map_span(maps[path], *current)
                        if not isinstance(result, str) and result[:2] != current:
                            totals["skipped"] += 1
                            report.append(f"SKIP {where}: doc line added or reworded since "
                                          f"{base}, left alone; the map gives "
                                          f"{spelled(match, line, *result[:2])}")
                        continue
                    source = numbers(old_matches[index])
                    if source != current:
                        result = map_span(maps[path], *source)
                        if not isinstance(result, str) and result[:2] == current:
                            totals["unchanged"] += 1
                            continue
                        mapped = result if isinstance(result, str) else spelled(
                            match, line, *result[:2])
                        totals["unmapped"] += 1
                        report.append(f"FAIL {where}: doc line edited since {base}; it "
                                      f"cited {spelled(match, line, *source)} then, the map "
                                      f"gives {mapped}, and it holds neither")
                        continue
                result = map_span(maps[path], *source)
                if max(n for n in source if n is not None) > lengths[path]:
                    result = f"past the end of the file at {base} ({lengths[path]} lines)"
                if isinstance(result, str):
                    totals["unmapped"] += 1
                    report.append(f"FAIL {where}: {result}")
                    continue
                start, end, note = result
                new = spelled(match, line, start, end)
                if new == old:
                    totals["unchanged"] += 1
                    continue
                totals["remapped"] += 1
                if note == "snapped":
                    totals["snapped"] += 1
                    report.append(f"NOTE {where} -> {new}: deleted endpoint snapped "
                                  "inside the range")
                elif note == "edited":
                    totals["edited"] += 1
                    report.append(f"NOTE {where} -> {new}: endpoint in an edited hunk, "
                                  "mapped to the hunk's new side")
                if not write:
                    report.append(f"WOULD {where} -> {new}")
                pieces.append(line[last:match.start()] + new)
                last = match.end()
            if pieces:
                lines[number - 1] = "".join(pieces) + line[last:]
                touched = True
        if touched:
            totals["docs"] += 1
            if write:
                with open(root / doc, "w", encoding="utf-8", newline="") as handle:
                    handle.write("".join(lines))
    return report, totals


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=gate.ROOT,
                        help="checkout root (default: this repository)")
    parser.add_argument("--from", dest="base", required=True, metavar="REV",
                        help="revision the citations are correct against")
    parser.add_argument("--to", dest="head", metavar="REV",
                        help="revision to move them to (default: the working tree)")
    parser.add_argument("--check", action="store_true",
                        help="dry run; exit 1 when a citation would change")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    try:
        for rev in revisions(args.base, args.head):
            run_git(root, ["rev-parse", "--verify", "--quiet", f"{rev}^{{commit}}"])
        report, totals = remap(root, args.base, args.head, write=not args.check)
    except (InvocationError, OSError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 2

    for line in report:
        print(line, file=sys.stderr if line.startswith("FAIL") else sys.stdout)
    verb = "would remap" if args.check else "remapped"
    print(f"doc citations {args.base} -> {args.head or 'the working tree'}: "
          f"{verb} {totals['remapped']} in {totals['docs']} files "
          f"({totals['snapped']} snapped, {totals['edited']} into an edited hunk), "
          f"{totals['unchanged']} already in place, {totals['skipped']} skipped, "
          f"{totals['unmapped']} unmapped")
    if totals["unmapped"] or (args.check and totals["remapped"]):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
