#!/usr/bin/env python3
"""Move `file:line` citations in the Markdown docs through a source diff.

An insertion above a cited line moves every citation below it. This tool reads
`git diff -U0 FROM TO` for each cited file that changed and rewrites the line
numbers so each citation points at the same code in TO. It reads citations and
scans documents exactly as `tools/check_doc_citations.py` does, by importing it.

The frame rule. A citation is taken to be correct against FROM only when its
Markdown line is unchanged since FROM. A line that was added or edited after
FROM is taken to be written against TO already and is left alone. That is what
makes a second run a no-op. Such citations are counted, and `--verbose` lists
the ones the map would move, so a human can decide.

What it does:

* A single line maps through the hunks. A deleted or replaced line cannot be
  mapped and is reported with the lines that replaced it.
* A range maps its endpoints. A deleted endpoint snaps to the nearest surviving
  line inside the range. A range with no surviving line is reported.
* A citation into a file that did not change, an external tree or a bare
  filename is left alone.
* A citation into a file renamed or deleted between FROM and TO is reported and
  never rewritten.
* A continuation, a code span that is only `:12` or `:12-34`, takes the path of
  the citation before it in the same paragraph or table row. The gate does not
  read continuations, but their numbers move with the file all the same. A
  `name:12` that is not a citation, such as `plans/98:240`, ends the carry.

It rewrites line numbers only, never paths or prose, so a document the same diff
edits is safe to process. Run `tools/check_doc_citations.py` afterwards; the
symbol check catches what a line map cannot see.

Usage:
  python3 tools/remap_doc_citations.py --from origin/master
  python3 tools/remap_doc_citations.py --from ORIG_HEAD --to HEAD
  python3 tools/remap_doc_citations.py --check --from origin/master --to HEAD

Exit status is 0 when nothing needed a human, 1 when `--check` would change a
citation or any citation could not be mapped, and 2 for an invalid invocation.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_doc_citations as gate  # noqa: E402
from check_doc_citations import CITATION, Corpus, InvocationError, run_git  # noqa: E402

# A continuation: a code span that is only `:12` or `:12-34`.
CONTINUATION = re.compile(r"(?<=`):(?P<start>\d+)(?:[-\u2013](?P<end>\d+))?(?=`)")
# Any `name:12` that is not a citation, such as a Markdown file or `plans/98:240`.
# It names a file the tool does not map, so it ends the carried path.
ANCHOR = re.compile(r"(?<![\w./-])[A-Za-z0-9_.-]*[./][A-Za-z0-9_./-]*:\d+")
HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
# Pin the diff shape against user configuration such as diff.noprefix.
DIFF = ["diff", "-U0", "--no-color", "--no-ext-diff", "--no-renames",
        "--src-prefix=a/", "--dst-prefix=b/"]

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
            current = found.setdefault(line[6:], []) if line.startswith("+++ b/") else None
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


def edited_lines(hunks: list[Hunk]) -> set[int]:
    """New-side line numbers a diff added or replaced."""
    return {number for _, _, c, d in hunks for number in range(c, c + d)}


def changed_files(root: Path, revs: list[str]) -> tuple[set[str], dict[str, str]]:
    """Paths modified in place, and renamed or deleted paths with what happened."""
    modified: set[str] = set()
    gone: dict[str, str] = {}
    for line in run_git(root, ["diff", "--name-status", "-M", "--no-color", *revs]).splitlines():
        fields = line.split("\t")
        status = fields[0][:1]
        if status == "M":
            modified.add(fields[1])
        elif status == "R":
            gone[fields[1]] = f"renamed to {fields[2]}"
        elif status == "D":
            gone[fields[1]] = "deleted"
    return modified, gone


def remap(root: Path, base: str, head: str | None, write: bool,
          verbose: bool = False) -> tuple[list[str], dict[str, int]]:
    """Remap every citation; return the report lines and the counters."""
    revs = revisions(base, head)
    corpus = Corpus(root)
    modified, gone = changed_files(root, revs)
    cited = {gate.normalized(c.path) for doc in corpus.docs
             for c in gate.citations_in(doc, corpus.document(doc))}
    maps = hunks_by_file(root, revs, sorted(cited & modified))
    # Docs are always compared with the working tree, because that is what is
    # rewritten. A doc absent at FROM is entirely new.
    at_base = set(run_git(root, ["ls-tree", "-r", "--name-only", base]).splitlines())
    doc_edits = hunks_by_file(root, [base], [d for d in corpus.docs if d in at_base])

    totals = {"remapped": 0, "unchanged": 0, "snapped": 0, "edited": 0,
              "unmapped": 0, "docs": 0}
    report: list[str] = []
    for doc in corpus.docs:
        with open(root / doc, encoding="utf-8", errors="replace", newline="") as handle:
            text = handle.read()
        lines = text.splitlines(keepends=True)
        fresh = (edited_lines(doc_edits.get(doc, [])) if doc in at_base
                 else set(range(1, len(lines) + 1)))
        touched = False
        carried: str | None = None
        for number, line in enumerate(lines, start=1):
            # A paragraph carries its path across wrapped lines. A blank line
            # ends it, and each table row stands alone.
            if not line.strip() or line.lstrip().startswith("|"):
                carried = None
            pieces: list[str] = []
            last = 0
            found = sorted([*CITATION.finditer(line), *CONTINUATION.finditer(line),
                            *ANCHOR.finditer(line)], key=lambda match: match.start())
            for match in found:
                if match.re is ANCHOR:
                    if CITATION.match(line, match.start()) is None:
                        carried = None
                    continue
                if match.re is CITATION:
                    carried = gate.normalized(match.group("path"))
                if carried is None:
                    continue
                path = carried
                old = match.group(0)
                shown = old if match.re is CITATION else f"{path} {old}"
                where = f"{doc}:{number}: {shown}"
                if "/" not in path:
                    continue  # A bare filename, which the gate does not resolve.
                if path in gone:
                    totals["unmapped"] += 1
                    report.append(f"FAIL {where}: cited file {gone[path]}, not rewritten")
                    continue
                if path not in maps:
                    continue
                result = map_span(maps[path], int(match.group("start")),
                                  match.group("end") and int(match.group("end")))
                if isinstance(result, str):
                    totals["unmapped"] += 1
                    report.append(f"FAIL {where}: {result}")
                    continue
                start, end, snapped = result
                new = (line[match.start():match.start("start")] + str(start)
                       + ("" if end is None else
                          line[match.end("start"):match.start("end")] + str(end)))
                if new == old:
                    totals["unchanged"] += 1
                    continue
                if number in fresh:
                    totals["edited"] += 1
                    if verbose:
                            report.append(f"SKIP {where}: doc line edited since {base}, "
                                      f"left alone; the map gives {new}")
                    continue
                totals["remapped"] += 1
                if snapped:
                    totals["snapped"] += 1
                    report.append(f"NOTE {where} -> {new}: deleted endpoint snapped inside the range")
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


def map_span(hunks: list[Hunk], start: int, end: int | None) -> tuple[int, int | None, bool] | str:
    """The mapped (start, end, snapped), or the reason it cannot be mapped."""
    if end is None:
        new, hunk = locate(hunks, start)
        if new is not None:
            return new, None, False
        _, _, c, d = hunk
        if d == 0:
            return "cited line deleted"
        replaced = str(c) if d == 1 else f"{c}-{c + d - 1}"
        return f"cited line deleted or edited; it was replaced by line {replaced}"
    if end < start:
        return "range runs backwards"
    survivors = [new for new in (locate(hunks, old)[0] for old in range(start, end + 1))
                 if new is not None]
    if not survivors:
        return "every line of the range was deleted or edited"
    first, final = survivors[0], survivors[-1]
    snapped = locate(hunks, start)[0] != first or locate(hunks, end)[0] != final
    return first, final, snapped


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
    parser.add_argument("--verbose", action="store_true",
                        help="list citations left alone on edited doc lines")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    try:
        for rev in revisions(args.base, args.head):
            run_git(root, ["rev-parse", "--verify", "--quiet", f"{rev}^{{commit}}"])
        report, totals = remap(root, args.base, args.head, write=not args.check,
                                verbose=args.verbose)
    except (InvocationError, OSError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 2

    for line in report:
        print(line, file=sys.stderr if line.startswith("FAIL") else sys.stdout)
    verb = "would remap" if args.check else "remapped"
    print(f"doc citations {args.base} -> {args.head or 'the working tree'}: "
          f"{verb} {totals['remapped']} in {totals['docs']} files "
          f"({totals['snapped']} snapped), {totals['unchanged']} already in place, "
          f"{totals['edited']} left on edited doc lines, {totals['unmapped']} unmapped")
    if totals["unmapped"] or (args.check and totals["remapped"]):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
