"""Mutation-oriented contracts for simulator ownership and triggers."""
from pathlib import Path
import importlib.util
import json
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("check_sim_scenarios", ROOT / "tools/check_sim_scenarios.py")
assert SPEC and SPEC.loader
CHECKER = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = CHECKER
SPEC.loader.exec_module(CHECKER)
CI_SPEC = importlib.util.spec_from_file_location("check_ci_workflows", ROOT / "tools/check_ci_workflows.py")
assert CI_SPEC and CI_SPEC.loader
CI_CHECKER = importlib.util.module_from_spec(CI_SPEC)
sys.modules[CI_SPEC.name] = CI_CHECKER
CI_SPEC.loader.exec_module(CI_CHECKER)

class SimCIContractTest(unittest.TestCase):
  def copy_fixture(self, root: Path) -> Path:
    scenarios = root / "sim/scenarios"
    scenarios.mkdir(parents=True)
    for path in (ROOT / "sim/scenarios").rglob("*.txt"):
      target = scenarios / path.relative_to(ROOT / "sim/scenarios")
      target.parent.mkdir(parents=True, exist_ok=True)
      target.touch()
    manifest = root / "manifest.json"
    manifest.write_text((ROOT / "sim/scenarios/manifest.json").read_text(), encoding="utf-8")
    return manifest

  def test_manifest_is_complete(self):
    self.assertEqual(CHECKER.check_manifest(ROOT, ROOT / "sim/scenarios/manifest.json"), [])

  def test_certified_scenarios_cover_every_query_page(self):
    source = (ROOT / "src/FurbleUI.cpp").read_text(encoding="utf-8")
    map_match = re.search(
      r"const std::pair<const char \*, const char \*> pages\[\] = \{(.*?)\n    \};",
      source,
      re.S,
    )
    self.assertIsNotNone(map_match)
    query_pages = set(re.findall(r'\{m_[^,]+,\s*"([^"]+)"', map_match.group(1)))
    self.assertTrue(query_pages)

    document = json.loads((ROOT / "sim/scenarios/manifest.json").read_text(encoding="utf-8"))
    asserted_pages = set()
    for entry in document["scenarios"]:
      if entry.get("certified"):
        text = (ROOT / entry["path"]).read_text(encoding="utf-8")
        asserted_pages.update(re.findall(r"^assert ui\.page ([^\s]+)", text, re.M))

    # The root page is returned before the map, and level_main is an action
    # alias whose canonical query result is already the mapped "level" page.
    self.assertEqual(query_pages - asserted_pages, set())

  def test_new_unlisted_scenario_is_rejected(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      (root / "sim/scenarios/e2e/new.txt").touch()
      self.assertIn("missing manifest entry: sim/scenarios/e2e/new.txt", CHECKER.check_manifest(root, manifest))

  def test_renamed_scenario_reports_stale_and_missing(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      old = root / "sim/scenarios/e2e/connect-flow.txt"
      old.rename(old.with_name("connect-renamed.txt"))
      errors = CHECKER.check_manifest(root, manifest)
      self.assertIn("missing manifest entry: sim/scenarios/e2e/connect-renamed.txt", errors)
      self.assertIn("stale manifest entry: sim/scenarios/e2e/connect-flow.txt", errors)

  def test_duplicate_entry_and_boolean_exit_are_rejected(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      document = json.loads(manifest.read_text())
      duplicate = dict(document["scenarios"][0])
      duplicate["expected_exit"] = True
      document["scenarios"].append(duplicate)
      manifest.write_text(json.dumps(document), encoding="utf-8")
      errors = CHECKER.check_manifest(root, manifest)
      self.assertTrue(any("duplicate manifest entry" in error for error in errors))
      self.assertTrue(any("expected_exit must be an integer" in error for error in errors))

  def test_nested_certified_e2e_is_selected_by_manifest_runner(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      nested = root / "sim/scenarios/e2e/nested/new.txt"
      nested.parent.mkdir(parents=True)
      nested.touch()
      document = json.loads(manifest.read_text())
      document["scenarios"].append({
        "path": "sim/scenarios/e2e/nested/new.txt",
        "suite": "e2e",
        "owner": "sim-e2e",
        "boards": ["m5stick-s3"],
        "capabilities": [],
        "expected_exit": 0,
        "certified": True,
      })
      manifest.write_text(json.dumps(document), encoding="utf-8")
      self.assertEqual(CHECKER.check_manifest(root, manifest), [])
      self.assertIn("sim/scenarios/e2e/nested/new.txt",
                    CHECKER.certified_paths(root, manifest, "e2e", "m5stick-s3"))

  def test_certified_bughunt_is_selected_per_board_and_noncertified_is_skipped(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      document = json.loads(manifest.read_text())
      certified = next(entry for entry in document["scenarios"]
                       if entry["path"] == "sim/scenarios/bughunt/page-matrix.txt")
      historical = next(entry for entry in document["scenarios"]
                        if entry["path"] == "sim/scenarios/bughunt/interval-back-trap.txt")
      selected = CHECKER.certified_paths(root, manifest, "bughunt", "m5stack-core")
      self.assertIn(certified["path"], selected)
      self.assertNotIn(historical["path"], selected)

  def test_unknown_scenario_subdirectory_is_rejected(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      unknown = root / "sim/scenarios/orphan/new.txt"
      unknown.parent.mkdir(parents=True)
      unknown.touch()
      document = json.loads(manifest.read_text())
      document["scenarios"].append({
        "path": "sim/scenarios/orphan/new.txt",
        "suite": "power-gate",
        "owner": "sim-power",
        "boards": ["m5stick-s3"],
        "capabilities": [],
        "expected_exit": 0,
        "certified": True,
      })
      manifest.write_text(json.dumps(document), encoding="utf-8")
      self.assertIn("sim/scenarios/orphan/new.txt: path is outside a supported suite",
                    CHECKER.check_manifest(root, manifest))

  def test_required_ci_suite_board_selection_cannot_be_empty(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory)
      manifest = self.copy_fixture(root)
      document = json.loads(manifest.read_text())
      for entry in document["scenarios"]:
        if entry["suite"] == "bughunt" and "m5stack-core" in entry["boards"]:
          entry["certified"] = False
          entry["reason"] = "mutation fixture"
      manifest.write_text(json.dumps(document), encoding="utf-8")
      error = "bughunt: no certified scenarios for required board m5stack-core"
      self.assertIn(error, CHECKER.check_manifest(root, manifest))
      with self.assertRaisesRegex(ValueError, error):
        CHECKER.certified_paths(root, manifest, "bughunt", "m5stack-core")

  def test_trigger_paths_are_exact_and_equivalent(self):
    text = (ROOT / ".github/workflows/sim-e2e.yml").read_text(encoding="utf-8")
    document = CI_CHECKER._load_text(text)
    expected = ["src/**", "include/**", "lib/furble/**", "lib/preferences/**", "lib/blowfish/**", "lib/testing/**", "components/icons/**", "sim/**", "tests/corpus/**", "tests/fuzz/**", "tests/host/CMakeLists.txt", "tests/host/fuzz/**", "tests/host/mqtt/**", "tests/host/ota_mqtt_protocol_test.cpp", "sdkconfig.*", "tools/gen_lv_conf.py", "tools/gen_sim_sdkconfig.py", "tools/check_sim_scenarios.py", "tools/check_fuzz.py", "sim/scenarios/manifest.json", "tools/ci-apt-install.sh", ".github/workflows/sim-e2e.yml"]
    self.assertEqual(document["on"]["pull_request"]["paths"], expected)
    self.assertEqual(document["on"]["push"]["paths"], expected)
    self.assertNotIn("- 'lib/**'", text)
    self.assertNotIn("- 'test/**'", text)
    self.assertEqual(text.count("Build 320x240 (M5Stack Core) simulator"), 1)
    self.assertIn("--list-certified --suite bughunt --board m5stick-s3", text)
    self.assertIn("--list-certified --suite bughunt --board \"$board\"", text)
    self.assertIn("FURBLE_SIM_BOARD_ID=m5stick-c", text)
    self.assertIn("FURBLE_SIM_BOARD_ID=m5stack-core", text)
    self.assertIn("FURBLE_SIM_BOARD_ID=lilygo-tdeck", text)
    self.assertIn("FURBLE_SIM_BOARD_ID=lilygo-twatch-ultra", text)
    self.assertIn("FURBLE_SIM_BOARD_ID=lilygo-tbeam-supreme", text)
    self.assertGreaterEqual(text.count("if ! scenarios=$(python3 tools/check_sim_scenarios.py"), 2)
    self.assertGreaterEqual(text.count('if [ -z "$scenarios" ]'), 2)

  def test_lilygo_simulator_lanes_use_distinct_builds_and_boards(self):
    text = (ROOT / ".github/workflows/sim-e2e.yml").read_text(encoding="utf-8")
    for board, build, sdk in (
        ("lilygo-tdeck", "build-tdeck", "FURBLE_LILYGO_TDECK"),
        ("lilygo-twatch-ultra", "build-twatch-ultra", "FURBLE_LILYGO_TWATCH_ULTRA"),
        ("lilygo-tbeam-supreme", "build-tbeam-supreme", "FURBLE_LILYGO_TBEAM_SUPREME"),
    ):
      self.assertIn(f"FURBLE_SIM_BUILD_DIR: ${{{{ github.workspace }}}}/sim/{build}", text)
      self.assertIn(f"FURBLE_SIM_FURBLE_BOARD: {sdk}", text)
      self.assertIn(f"FURBLE_SIM_BOARD_ID={board} \\\n            FURBLE_SIM_BIN=sim/{build}/furble-sim \\\n            sh sim/scripts/run-e2e.sh", text)
    self.assertGreaterEqual(text.count("FURBLE_SIM_M5GFX_BOARD: board_M5StampS3"), 3)
    manifest = json.loads((ROOT / "sim/scenarios/manifest.json").read_text(encoding="utf-8"))
    certified = {entry["path"] for entry in manifest["scenarios"] if entry.get("certified")}
    for scenario in (
        "sim/scenarios/e2e/board-row-tdeck.txt",
        "sim/scenarios/e2e/board-row-twatch-ultra.txt",
        "sim/scenarios/e2e/tdeck-keyboard-nav.txt",
        "sim/scenarios/e2e/tdeck-gps-sd.txt",
        "sim/scenarios/e2e/tbeam-supreme-l76k.txt",
        "sim/scenarios/e2e/tbeam-supreme-m10s.txt",
    ):
      self.assertIn(scenario, certified)

    power = (ROOT / ".github/workflows/power-gate.yml").read_text(encoding="utf-8")
    self.assertIn("--list-certified --suite power-gate --board m5stick-s3", power)
    self.assertIn("- 'tools/check_sim_scenarios.py'", power)
    self.assertIn("if ! scenarios=$(python3 tools/check_sim_scenarios.py", power)
    self.assertIn('if [ -z "$scenarios" ]', power)

  def test_sim_e2e_runs_the_documentation_token_gate(self):
    text = (ROOT / ".github/workflows/sim-e2e.yml").read_text(encoding="utf-8")
    self.assertIn("sh sim/scripts/check-doc-tokens.sh", text)
