"""Regression tests for the stacked-PR workflow trigger checker."""

from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import json
import re
import shutil
import sys
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CHECKER_PATH = ROOT / "tools" / "check_ci_workflows.py"
SPEC = spec_from_file_location("check_ci_workflows", CHECKER_PATH)
assert SPEC is not None and SPEC.loader is not None
CHECKER = module_from_spec(SPEC)
sys.modules[SPEC.name] = CHECKER
SPEC.loader.exec_module(CHECKER)

# The block every pull request workflow must carry. The last component gives
# every non-pull-request event its own group, because the default queue: single
# replaces a pending run in the same group even when cancel-in-progress is
# false.
CONCURRENCY_BLOCK = (
    "concurrency:\n"
    f"  group: {CHECKER.CONCURRENCY_GROUP}\n"
    "  cancel-in-progress: ${{ github.event_name == 'pull_request' }}\n"
)


class CheckCIWorkflowsTest(unittest.TestCase):
  def test_release_upload_job_has_scoped_write_permission(self):
    document = CHECKER._load_workflow(ROOT / ".github" / "workflows" / "release.yml")
    self.assertEqual(document["jobs"]["build"]["permissions"], {"contents": "read"})
    self.assertEqual(
        document["jobs"]["release"]["permissions"], {"contents": "write"}
    )

  def test_core_usb_debug_is_not_published_as_ota_manifest(self):
    for workflow_name in ("release.yml", "pages.yml"):
      document = CHECKER._load_workflow(ROOT / ".github" / "workflows" / workflow_name)
      matrix = document["jobs"]["build"]["strategy"]["matrix"]
      self.assertIn(
          {"platform": "m5stack-core", "variant": "-debug"},
          matrix["exclude"],
          workflow_name,
      )
  def test_installer_debug_selector_never_requests_core_manifest(self):
    self.assertIsNotNone(shutil.which("node"), "Node.js is required by this regression")
    installer = (ROOT / "web-installer" / "index.html").read_text(encoding="utf-8")
    scripts = re.findall(r"<script>(.*?)</script>", installer, re.DOTALL)
    script = next(script for script in scripts if "function updateManifest" in script)
    harness = r'''
      const vm = require("vm");
      const listeners = {};
      const state = {
        selected: {value: "m5stick-s3"},
        debug: {
          checked: true,
          disabled: false,
          addEventListener(event, callback) { listeners.debug = callback; }
        },
        button: {manifest: "", classList: {remove() {}}}
      };
      const document = {
        querySelector(selector) {
          return selector === 'input[name="type"]:checked' ? state.selected : state.button;
        },
        querySelectorAll() {
          return {forEach(callback) {
            callback({addEventListener(event, handler) { listeners.board = handler; }});
          }};
        },
        getElementById(id) { return id === "debug" ? state.debug : state.button; }
      };
      const context = {document};
      vm.runInNewContext(SCRIPT, context);
      listeners.board();
      if (state.button.manifest !== "./manifest_m5stick-s3-debug.json" || state.debug.disabled) process.exit(1);
      state.selected = {value: "m5stack-core"};
      listeners.board();
      if (state.button.manifest !== "./manifest_m5stack-core.json" || !state.debug.disabled || state.debug.checked) process.exit(2);
      state.selected = {value: "m5stick-s3"};
      state.debug.checked = true;
      listeners.board();
      if (state.button.manifest !== "./manifest_m5stick-s3-debug.json" || state.debug.disabled) process.exit(3);
      state.debug.checked = false;
      listeners.debug();
      if (state.button.manifest !== "./manifest_m5stick-s3.json") process.exit(4);
      state.selected = null;
      const previous = state.button.manifest;
      listeners.board();
      if (state.button.manifest !== previous) process.exit(5);
    '''
    result = subprocess.run(
        ["node", "-e", "const SCRIPT = process.argv[1];" + harness, script],
        check=False,
        capture_output=True,
        text=True,
    )
    self.assertEqual(result.returncode, 0, result.stderr)

  def lint(self, text: str) -> list[str]:
    with tempfile.NamedTemporaryFile(
        mode="w", suffix=".yml", encoding="utf-8"
    ) as workflow:
      workflow.write(text)
      workflow.flush()
      return CHECKER.lint_workflow(Path(workflow.name))

  def test_current_validation_workflows_pass(self):
    workflow_root = ROOT / ".github" / "workflows"
    workflow_paths = CHECKER._workflow_paths(workflow_root)
    checked = 0
    for path in workflow_paths:
      if "pull_request" in CHECKER.event_blocks(
          path.read_text(encoding="utf-8").splitlines()
      ):
        checked += 1
        self.assertEqual(CHECKER.lint_workflow(path), [], path.name)
    self.assertGreater(checked, 0)

  def test_concurrency_contract_is_structural(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
"""
        + CONCURRENCY_BLOCK
    )
    self.assertEqual(errors, [])

  def test_pull_request_workflow_without_concurrency_is_rejected(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
"""
    )
    self.assertIn("pull_request workflow has no concurrency block", errors)

  def test_concurrency_group_requires_a_non_pull_request_run_key(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
concurrency:
  group: ${{ github.workflow }}-${{ github.ref }}
  cancel-in-progress: ${{ github.event_name == 'pull_request' }}
"""
    )
    self.assertIn(
        "concurrency group must be the workflow, the ref and a run key for "
        "non-pull-request events",
        errors,
    )

  def test_concurrency_queue_with_a_cancellable_cancel_is_rejected(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
"""
        + CONCURRENCY_BLOCK
        + "  queue: max\n"
    )
    self.assertIn(
        "concurrency queue cannot be combined with a cancel-in-progress "
        "that can evaluate true",
        errors,
    )

  def test_concurrency_queue_with_a_false_cancel_is_allowed(self):
    errors = self.lint(
        """name: test
on:
  push:
    tags: ["v*"]
concurrency:
  group: pages
  cancel-in-progress: false
  queue: max
"""
    )
    self.assertEqual(errors, [])

  def test_release_and_pages_are_exempt_from_the_pull_request_contract(self):
    for name in ("release.yml", "pages.yml"):
      document = CHECKER._load_workflow(ROOT / ".github" / "workflows" / name)
      self.assertEqual(CHECKER._lint_concurrency(document), [], name)

  def test_branches_ignore_is_a_base_branch_filter(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    branches-ignore: [master]
    paths: [src/**]
  workflow_dispatch:
"""
    )
    self.assertIn("pull_request has a base-branch filter", errors)

  def test_quoted_keys_and_nonstandard_indentation_are_structural(self):
    errors = self.lint(
        """name: test
'on':
      'pull_request':
            'branches-ignore': [master]
            'paths': [src/**]
      'workflow_dispatch': {}
"""
    )
    self.assertIn("pull_request has a base-branch filter", errors)
    self.assertNotIn("pull_request has no path filter", errors)
    self.assertNotIn("has no workflow_dispatch trigger", errors)

  def test_flow_mapping_preserves_on_and_nested_event_keys(self):
    errors = self.lint(
        """name: test
on: {"pull_request": {"branches": [master], "paths": [src/**]}, "workflow_dispatch": {}}
"""
    )
    self.assertIn("pull_request has a base-branch filter", errors)
    self.assertEqual(
        CHECKER.event_blocks(
            [
                'on: {"pull_request": {"paths": [src/**]}, '
                '"workflow_dispatch": {}}'
            ]
        )["pull_request"].keys,
        frozenset({"paths"}),
    )

  def test_scalar_pull_request_target_is_rejected(self):
    errors = self.lint(
        """name: unsafe
on: pull_request_target
"""
    )
    self.assertIn("uses pull_request_target", errors)

  def test_scalar_pull_request_requires_paths_and_dispatch(self):
    errors = self.lint(
        """name: incomplete
on: pull_request
"""
    )
    self.assertIn("pull_request has no path filter", errors)
    self.assertIn("has no workflow_dispatch trigger", errors)

  def test_mixed_sequence_trigger_events_are_structural(self):
    errors = self.lint(
        """name: unsafe
on: [pull_request_target, workflow_dispatch]
"""
    )
    self.assertIn("uses pull_request_target", errors)

  def test_sequence_pull_request_requires_paths_but_has_dispatch(self):
    errors = self.lint(
        """name: incomplete
on: [pull_request, workflow_dispatch]
"""
    )
    self.assertIn("pull_request has no path filter", errors)
    self.assertNotIn("has no workflow_dispatch trigger", errors)

  def test_sequence_alias_target_is_rejected(self):
    errors = self.lint(
        """name: unsafe
events: &events [pull_request_target, workflow_dispatch]
on: *events
"""
    )
    self.assertIn("uses pull_request_target", errors)

  def test_write_pull_request_permission_is_structural(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
permissions: {"pull-requests": write}
"""
    )
    self.assertIn("requests pull-requests: write for pull_request runs", errors)

  def test_new_pull_request_workflow_is_not_silently_omitted(self):
    with tempfile.TemporaryDirectory(prefix="furble-ci-workflow-") as root:
      workflow_root = Path(root) / ".github" / "workflows"
      workflow_root.mkdir(parents=True)
      (workflow_root / "new.yml").write_text(
          """name: new
on:
  pull_request:
    paths: [src/**]
""",
          encoding="utf-8",
      )
      result = subprocess.run(
          [sys.executable, str(CHECKER_PATH), "--root", root],
          check=False,
          capture_output=True,
          text=True,
      )
      self.assertNotEqual(result.returncode, 0)
      self.assertIn("new.yml: has no workflow_dispatch trigger", result.stderr)

  def test_multiline_flow_mapping_keeps_branch_filter_structural(self):
    errors = self.lint(
        """name: test
on: {
  pull_request: {branches: [master], paths: [src/**]},
  workflow_dispatch: {}
}
"""
    )
    self.assertIn("pull_request has a base-branch filter", errors)

  def test_top_level_trigger_alias_is_resolved(self):
    errors = self.lint(
        """name: test
triggers: &events
  pull_request:
    paths: [src/**]
  workflow_dispatch:
on: *events
"""
        + CONCURRENCY_BLOCK
    )
    self.assertEqual(errors, [])
    self.assertEqual(
        CHECKER.event_blocks(
            [
                "triggers: &events",
                "  pull_request:",
                "    paths: [src/**]",
                "  workflow_dispatch:",
                "on: *events",
            ]
        )["pull_request"].keys,
        frozenset({"paths"}),
    )

  def test_anchored_pull_request_configuration_is_resolved(self):
    errors = self.lint(
        """name: test
on:
  pull_request: &pull_request
    branches-ignore: [master]
    paths: [src/**]
  workflow_dispatch:
"""
    )
    self.assertIn("pull_request has a base-branch filter", errors)

  def test_literal_run_text_does_not_grant_pull_request_write(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
jobs:
  test:
    steps:
      - run: |
          echo "pull_request:"
          echo "pull-requests: write"
"""
        + CONCURRENCY_BLOCK
    )
    self.assertEqual(errors, [])

  def test_folded_run_text_does_not_grant_pull_request_write(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
jobs:
  test:
    steps:
      - run: >-
          echo "pull_request:"
          echo "pull-requests: write"
"""
        + CONCURRENCY_BLOCK
    )
    self.assertEqual(errors, [])

  def test_yaml_parse_failure_is_fatal(self):
    with tempfile.TemporaryDirectory(prefix="furble-ci-workflow-") as root:
      workflow_root = Path(root) / ".github" / "workflows"
      workflow_root.mkdir(parents=True)
      (workflow_root / "broken.yml").write_text(
          "name: broken\non: [\n", encoding="utf-8"
      )
      result = subprocess.run(
          [sys.executable, str(CHECKER_PATH), "--root", root],
          check=False,
          capture_output=True,
          text=True,
      )
      self.assertNotEqual(result.returncode, 0)
      self.assertIn("broken.yml: YAML parse failed", result.stderr)

  def test_pull_request_target_is_rejected_even_without_pull_request(self):
    errors = self.lint(
        """name: unsafe
on:
  pull_request_target:
  workflow_dispatch:
"""
    )
    self.assertIn("uses pull_request_target", errors)

  def test_duplicate_yaml_keys_are_fatal(self):
    with tempfile.NamedTemporaryFile(
        mode="w", suffix=".yml", encoding="utf-8"
    ) as workflow:
      workflow.write("name: test\non: {}\non: {}\n")
      workflow.flush()
      with self.assertRaises(CHECKER.WorkflowParseError):
        CHECKER.lint_workflow(Path(workflow.name))

  def test_block_event_with_flow_configuration_is_structural(self):
    errors = self.lint(
        """name: test
on:
  pull_request: {branches-ignore: [master], paths: [src/**]}
  workflow_dispatch: {}
"""
    )
    self.assertIn("pull_request has a base-branch filter", errors)
    self.assertNotIn("pull_request has no path filter", errors)

  def test_firmware_filter_requires_full_manual_dispatch(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
jobs:
  changes:
    steps:
      - id: filter
        run: |
          firmware_changed=false
          changed_paths="$(git diff --name-only "$PR_BASE_SHA" "$CURRENT_SHA")"
"""
    )
    self.assertIn(
        "firmware change filter does not fully build manual dispatches", errors
    )

  def test_firmware_filter_rejects_multiple_root_fallback(self):
    errors = self.lint(
        """name: test
on:
  pull_request:
    paths: [src/**]
  workflow_dispatch:
jobs:
  changes:
    steps:
      - id: filter
        run: |
          if [[ "$EVENT_NAME" == "workflow_dispatch" ]]; then
            firmware_changed=true
          fi
          base_sha="$(git rev-list --max-parents=0 "$CURRENT_SHA")"
"""
    )
    self.assertIn(
        "firmware change filter can produce multiple base SHAs", errors
    )

  def test_platformio_profile_contract_is_structural(self):
    errors = CHECKER._lint_platformio_ci_contract(
        CHECKER._load_text(
            """name: PlatformIO CI
on:
  workflow_dispatch:
jobs:
  discover:
    env:
      MANDATORY_CORE_DEBUG: m5stack-core-usb-debug
      MANDATORY_CORE_OTA_DEBUG: m5stack-core-debug
  build: {}
"""
        )
    )
    self.assertEqual(errors, [])

  def test_platformio_profile_contract_rejects_unsafe_opt_in(self):
    errors = CHECKER._lint_platformio_ci_contract(
        CHECKER._load_text(
            """name: PlatformIO CI
on:
  workflow_dispatch:
    inputs:
      core_ota_debug:
        type: string
        required: true
        default: true
jobs:
  discover:
    env:
      MANDATORY_CORE_DEBUG: m5stack-core-debug
      OPTIONAL_CORE_DEBUG: m5stack-core-usb-debug
  build:
    continue-on-error: true
"""
        )
    )
    self.assertIn("PlatformIO CI must not offer a core_ota_debug opt-in", errors)
    self.assertIn("PlatformIO CI mandatory Core debug profile is incorrect", errors)
    self.assertIn("PlatformIO CI mandatory Core OTA debug profile is incorrect", errors)
    self.assertIn("PlatformIO CI Core OTA debug profile must not be optional", errors)
    self.assertIn("PlatformIO CI firmware build must fail strictly", errors)


  def _run_discover(self, workflow_text: str | None = None) -> list[str]:
    """Run main.yml's discover step on the real platformio.ini."""

    document = (
        CHECKER._load_text(workflow_text)
        if workflow_text is not None
        else CHECKER._load_workflow(ROOT / ".github" / "workflows" / "main.yml")
    )
    job = document["jobs"]["discover"]
    step = next(s for s in job["steps"] if s.get("id") == "environments")
    with tempfile.TemporaryDirectory() as scratch:
      shutil.copy(ROOT / "platformio.ini", Path(scratch) / "platformio.ini")
      output = Path(scratch) / "github_output"
      env = {"PATH": "/usr/bin:/bin", "GITHUB_OUTPUT": str(output)}
      env.update({key: str(value) for key, value in job["env"].items()})
      subprocess.run(
          ["bash", "-c", step["run"]], cwd=scratch, env=env, check=True,
          capture_output=True, text=True,
      )
      line = output.read_text(encoding="utf-8").strip()
    self.assertTrue(line.startswith("matrix="), line)
    return json.loads(line.removeprefix("matrix="))["platform"]

  def test_discover_emits_both_mandatory_core_debug_profiles(self):
    # Nine release envs, then one debug env per board with both Core debug
    # profiles in place of m5stack-core-debug alone: 19 in all. The two LilyGO
    # boards joined the release list in plan 387 and the CoreS3 in plan 393,
    # each with its own debug env.
    self.assertEqual(
        self._run_discover(),
        [
            "m5stick-c",
            "m5stick-c-plus",
            "m5stack-core",
            "m5stack-core2",
            "m5stack-cores3",
            "m5stick-s3",
            "lilygo-tdeck",
            "lilygo-twatch-ultra",
            "waveshare-s3-eth",
            "m5stick-c-debug",
            "m5stick-c-plus-debug",
            "m5stack-core-usb-debug",
            "m5stack-core-debug",
            "m5stack-core2-debug",
            "m5stack-cores3-debug",
            "m5stick-s3-debug",
            "lilygo-tdeck-debug",
            "lilygo-twatch-ultra-debug",
            "waveshare-s3-eth-debug",
            # the release list is the order the discover step reads, so both
            # LilyGO entries sit before the Waveshare one there too
        ],
    )

  def test_discover_test_catches_a_dropped_core_ota_profile(self):
    text = (ROOT / ".github" / "workflows" / "main.yml").read_text(encoding="utf-8")
    dropped = text.replace(
        ',\n                   os.environ["MANDATORY_CORE_OTA_DEBUG"]]', "]", 1
    )
    self.assertNotEqual(dropped, text)
    self.assertNotIn("m5stack-core-debug", self._run_discover(dropped))

  def test_every_apt_step_uses_the_shared_helper(self):
    for workflow_name in (
        "coverage.yml",
        "static-analysis.yml",
        "power-gate.yml",
        "ui-screenshots.yml",
        "sim-e2e.yml",
    ):
      document = CHECKER._load_workflow(
          ROOT / ".github" / "workflows" / workflow_name)
      self.assertEqual(
          CHECKER._lint_apt_through_helper(document), [],
          f"{workflow_name} still calls apt directly",
      )
      scripts = "\n".join(
          step["run"]
          for _, step in CHECKER._steps(document)
          if isinstance(step.get("run"), str)
      )
      self.assertIn(CHECKER.APT_HELPER, scripts, workflow_name)

  def test_direct_apt_call_is_rejected(self):
    document = CHECKER._load_text("""
'on': pull_request
jobs:
  build:
    steps:
      - name: Install SDL2 and Clang
        run: |
          sudo apt-get update
          sudo apt-get install --no-install-recommends -y clang libsdl2-dev
""")
    errors = CHECKER._lint_apt_through_helper(document)
    self.assertEqual(len(errors), 2, errors)
    self.assertTrue(all(CHECKER.APT_HELPER in error for error in errors), errors)

  def test_apt_failure_suppression_is_rejected(self):
    document = CHECKER._load_text("""
'on': pull_request
jobs:
  build:
    steps:
      - run: |
          sudo apt-get update || true
""")
    errors = CHECKER._lint_apt_through_helper(document)
    self.assertEqual(len(errors), 1, errors)

  def test_apt_in_a_comment_is_allowed(self):
    document = CHECKER._load_text("""
'on': pull_request
jobs:
  build:
    steps:
      - run: |
          # sudo apt-get update is done by tools/ci-apt-install.sh
          sh tools/ci-apt-install.sh clang
""")
    self.assertEqual(CHECKER._lint_apt_through_helper(document), [])

  def test_apt_lint_applies_without_a_pull_request_trigger(self):
    document = CHECKER._load_text("""
'on':
  push:
    branches: [master]
jobs:
  build:
    steps:
      - run: sudo apt-get install -y clang
""")
    self.assertEqual(CHECKER._lint_document(document), [
        "job 'build' calls apt directly, use tools/ci-apt-install.sh so a "
        "broken third-party source cannot fail the step: "
        "sudo apt-get install -y clang",
    ])


if __name__ == "__main__":
  unittest.main()
