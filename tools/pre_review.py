#!/usr/bin/env python3
"""Run the quick pre-review gates against a branch.

This is the local entry point used before pushing and by the pre-review CI
workflow. It deliberately wraps the individual scanners instead of
reimplementing their rules, so the same command is used in both places.

Usage:
  python3 tools/pre_review.py
  python3 tools/pre_review.py --base origin/master
  python3 tools/pre_review.py --base <sha> --skip-unit
  python3 tools/pre_review.py --unit-only
  python3 tools/pre_review.py --repo . --sanitized

Exit status is 0 when every selected gate passes, 1 when a gate fails, and 2
for an invalid invocation or a missing tool.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PYTHON = sys.executable or "python3"

# The scanner unit tests are discovered, not listed. A hand-written list is how
# tests.test_check_partition_tables stayed out of this gate while the same test
# ran in CI and failed: pre-review printed PASS: 13 gates with a red job behind
# it. Every tests/test_check_<scanner>.py module now joins the gate by existing.
SCANNER_UNIT_TEST_MODULES = "test_check_*.py"

# Unit tests for the tools that are not scanners. They belong in the same gate
# for the same reason: they run without an ESP-IDF build and in a few seconds.
EXTRA_UNIT_TESTS = ("tests.test_plot_companion_power", "tests.test_remap_doc_citations")


def scanner_unit_tests(root: Path) -> list[str]:
  """Return every scanner unit test module, plus the non-scanner tools."""
  modules = sorted(
    f"tests.{path.stem}" for path in (root / "tests").glob(SCANNER_UNIT_TEST_MODULES)
  )
  return modules + list(EXTRA_UNIT_TESTS)


def run(label: str, command: list[str], cwd: Path) -> bool:
  print(f"\n== {label} ==", flush=True)
  print("$ " + " ".join(command), flush=True)
  result = subprocess.run(command, cwd=cwd)
  if result.returncode != 0:
    print(f"FAIL: {label} (exit {result.returncode})", file=sys.stderr)
    return False
  print(f"PASS: {label}", flush=True)
  return True


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument("--repo", type=Path, default=ROOT,
                      help="checkout root (default: this repository)")
  parser.add_argument("--base", default="origin/master",
                      help="git base revision (default: origin/master)")
  parser.add_argument("--head", default="HEAD", help="git head revision")
  parser.add_argument("--skip-unit", action="store_true",
                      help="skip the scanner unit tests (CI runs them separately)")
  parser.add_argument("--unit-only", action="store_true",
                      help="run only the scanner unit tests")
  parser.add_argument("--sanitized", action="store_true",
                      help="also run the ASan/UBSan host subset")
  args = parser.parse_args(argv)

  root = args.repo.resolve()
  if not (root / "tools" / "check_pr_hygiene.py").is_file():
    print(f"FAIL: {root} does not look like the furble repository", file=sys.stderr)
    return 2

  if args.unit_only and args.skip_unit:
    print("FAIL: --unit-only and --skip-unit select no gate", file=sys.stderr)
    return 2

  revision_range = f"{args.base}...{args.head}"
  gates: list[tuple[str, list[str]]] = [] if args.unit_only else [
      ("whitespace", ["git", "diff", "--check", revision_range]),
      ("diff hygiene",
       [PYTHON, "tools/check_pr_hygiene.py", "--repo", str(root), revision_range]),
      ("settings contracts",
       [PYTHON, "tools/check_settings_contracts.py", "--root", str(root),
        "--base", args.base, "--head", args.head]),
      ("clang-format",
       [PYTHON, "tools/check_format.py", "--root", str(root),
        "--base", args.base, "--head", args.head]),
      ("C++ safety",
       [PYTHON, "tools/check_cpp_safety.py", "--root", str(root),
        "--base", args.base, "--head", args.head]),
      ("CI workflow contract", [PYTHON, "tools/check_ci_workflows.py"]),
      ("simulator scenario manifest", [PYTHON, "tools/check_sim_scenarios.py"]),
      ("simulator hardware coverage", [PYTHON, "tools/check_sim_coverage.py"]),
      ("simulator heap escape",
       [PYTHON, "tools/check_sim_heap_escape.py", "--root", str(root)]),
      ("coupling ratchet",
       [PYTHON, "tools/check_coupling_ratchet.py", "--root", str(root), "--base", args.base]),
      ("datasheet citations",
       [PYTHON, "tools/check_datasheet_citations.py", "--root", str(root)]),
      ("M5GFX board pinning",
       [PYTHON, "tools/check_m5gfx_pinning.py", "--root", str(root)]),
      ("documentation citations",
       [PYTHON, "tools/check_doc_citations.py", "--root", str(root)]),
  ]
  if not args.skip_unit:
    gates.append(("scanner unit tests",
                  [PYTHON, "-m", "unittest", *scanner_unit_tests(root)]))
  if args.sanitized:
    gates.append(("sanitized host subset",
                  ["sh", "tools/run_sanitized_host_tests.sh", "--clean"]))

  failed: list[str] = []
  for label, command in gates:
    if not run(label, command, root):
      failed.append(label)

  print("\n== pre-review summary ==")
  if failed:
    print("FAIL: " + ", ".join(failed), file=sys.stderr)
    return 1
  print(f"PASS: {len(gates)} gates")
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
