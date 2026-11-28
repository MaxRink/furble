# 561 - Review feedback for the citation remapper

Review record for PR #561 (`tools/remap-doc-citations`), which adds
`tools/remap_doc_citations.py`. The work is recorded as a follow-up in
[345](implemented/345-doc-citation-gate.md). An independent pre-push review read
commit `06231a28` against base `8feaf591` and reproduced every finding in scratch
git repositories. Copilot review was requested, but it posts no reviews on this
fork, so this record is the only review audit. The pull request has no review
threads.

"Fixed" means the branch changed. Every fix landed in `d5646344` or `4d8bba7d`,
and each one carries a unit test in `tests/test_remap_doc_citations.py`.

## Blocker

| Finding | State | Fix |
| :--- | :--- | :--- |
| An iterative remap failed silently. Edit a source, remap from `origin/master`, edit again and remap again, and the second run skipped the citation as "edited" and exited 0. | fixed | The three-case rule. An edited doc line is paired with its FROM side. A citation moves when it holds the old number and stays when it holds the mapped number. When it holds neither, it is reported and the run exits 1. A test covers the iterative case. |

## Should-fix

| Finding | State | Fix |
| :--- | :--- | :--- |
| A range endpoint inside a replaced hunk was snapped as if deleted, which dropped a definition line. | fixed | That endpoint maps to the hunk's new side, with its own note text. A deleted endpoint still snaps. |
| A doc path with a space or non-ASCII byte was misread from the diff header, so its citations shifted on every run. | fixed | The tab suffix is stripped and every git call uses `core.quotepath=off`. The same quoting defect in `tools/check_doc_citations.py` file discovery is fixed too. |
| The continuation carry ended only at a `name:N` anchor, so a bare `:N` after a different file's code span was rewritten against the wrong file. | fixed | Any path-like code span ends the carry. The plan 345 sentence that used the continuation form as a prose example now keeps its numbers outside code spans. |
| Skipped lines were reported only with `--verbose`. | fixed | `--verbose` is gone; skipped and unmapped lines are always reported. |
| The rebase recipe used bare `origin/master` and did not say that branch prose on a conflicting line must be re-applied. | fixed | The recipe uses `git merge-base HEAD origin/master`, runs the new base first and then `ORIG_HEAD`, and says to re-apply dropped prose. A test runs a real conflicting `git rebase` and proves that order. |
| No tests for the two-step recipe, a pure deletion above a citation, an insertion at line 0 or at EOF, or the iterative case. | fixed | All added. The tests share one template repository per class, which cut their time. |

## Nits

| Finding | State | Fix |
| :--- | :--- | :--- |
| Binary diffs gave an identity map with no warning. | fixed | `--no-textconv`. |
| A non-UTF-8 doc would be corrupted on write, and `splitlines()` split on characters git does not count as line breaks. | fixed | A doc that fails strict UTF-8 decoding is reported and never written. Lines split on `\n` only. |
| Allow-list entries were not honoured. | fixed | They are left alone. |

## Found while resyncing master

| Finding | State | Fix |
| :--- | :--- | :--- |
| A citation past the end of its file at FROM was mapped anyway, for example `src/main.cpp:291-292` against a 64-line file. | fixed | Reported instead, in `4d8bba7d`. |

The master resync the tool enables is not in this pull request. It touches 158
files and would conflict with every branch in flight, so it is held on
`docs/citation-resync` and lands after them.

## Gate

`python3 tools/check_review_threads.py --repo MaxRink/furble --pr 561`: 0
threads, 27 checks all passed on head `3e1a5460`.
