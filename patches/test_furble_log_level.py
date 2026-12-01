#!/usr/bin/env python3
"""Regression tests for the furble-scoped LOG_LOCAL_LEVEL middleware.

`patches/furble_log_level.py` must give the define to the project libraries
under lib/ and to nothing else, and must do nothing when build_src_flags does
not carry it (plans/347, Follow-up).
"""

from pathlib import Path
import os
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("furble_log_level.py")


class FakeConfig:
  def __init__(self, lib_dir):
    self.lib_dir = lib_dir

  def get(self, section, option):
    assert (section, option) == ("platformio", "lib_dir")
    return self.lib_dir


class FakeEnv:
  def __init__(self, src_build_flags, lib_dir="/unused/lib"):
    self.src_build_flags = src_build_flags
    self.lib_dir = lib_dir
    self.middlewares = []

  def subst(self, value):
    assert value == "$SRC_BUILD_FLAGS"
    return self.src_build_flags

  def ParseFlags(self, flags):
    defines = []
    for flag in flags.split():
      if flag.startswith("-D"):
        name, _, value = flag[2:].partition("=")
        defines.append([name, value] if value else name)
    return {"CPPDEFINES": defines}

  def GetProjectConfig(self):
    return FakeConfig(self.lib_dir)

  def AddBuildMiddleware(self, callback, pattern=None):
    self.middlewares.append((callback, pattern))


def run(env):
  namespace = {"Import": lambda _name: None, "env": env}
  exec(compile(SCRIPT.read_text(encoding="utf-8"), str(SCRIPT), "exec"), namespace)
  return namespace


class FurbleLogLevelTest(unittest.TestCase):
  def setUp(self):
    self.tmp = tempfile.TemporaryDirectory()
    self.project = Path(self.tmp.name) / "furble"
    for path in ("lib/furble", "src", ".pio/libdeps/m5stack-core-debug/M5GFX/src"):
      (self.project / path).mkdir(parents=True)
    self.lib_dir = str(self.project / "lib")
    self.in_lib_dir = run(FakeEnv(""))["in_lib_dir"]

  def tearDown(self):
    self.tmp.cleanup()

  def test_lib_source_matches(self):
    self.assertTrue(self.in_lib_dir(str(self.project / "lib/furble/Camera.cpp"), self.lib_dir))

  def test_libdeps_source_does_not_match(self):
    path = self.project / ".pio/libdeps/m5stack-core-debug/M5GFX/src/M5GFX.cpp"
    self.assertFalse(self.in_lib_dir(str(path), self.lib_dir))

  def test_src_source_does_not_match(self):
    self.assertFalse(self.in_lib_dir(str(self.project / "src/main.cpp"), self.lib_dir))

  def test_sibling_with_lib_prefix_does_not_match(self):
    self.assertFalse(self.in_lib_dir(str(self.project / "library/x.cpp"), self.lib_dir))

  def test_lib_source_through_a_symlink_matches(self):
    link = Path(self.tmp.name) / "worktree"
    os.symlink(self.project, link)
    self.assertTrue(self.in_lib_dir(str(link / "lib/furble/Camera.cpp"), self.lib_dir))
    self.assertTrue(self.in_lib_dir(str(self.project / "lib/furble/Camera.cpp"), str(link / "lib")))

  def test_no_define_registers_no_middleware(self):
    env = FakeEnv("-DFURBLE_CONSOLE=1")
    run(env)
    self.assertEqual(env.middlewares, [])

  def test_define_registers_one_middleware(self):
    env = FakeEnv("-DLOG_LOCAL_LEVEL=ESP_LOG_VERBOSE", self.lib_dir)
    namespace = run(env)
    self.assertEqual(len(env.middlewares), 1)
    self.assertEqual(namespace["level"], [["LOG_LOCAL_LEVEL", "ESP_LOG_VERBOSE"]])

  def test_middleware_adds_the_define_to_lib_sources_only(self):
    env = FakeEnv("-DLOG_LOCAL_LEVEL=ESP_LOG_VERBOSE", self.lib_dir)
    run(env)
    callback = env.middlewares[0][0]

    class Node:
      def __init__(self, path):
        self.path = path

      def srcnode(self):
        return self

      def get_abspath(self):
        return self.path

    class LibEnv(dict):
      def Object(self, node, CPPDEFINES):
        return [("object", node.path, CPPDEFINES)]

    lib_env = LibEnv(CPPDEFINES=["FURBLE_CONSOLE"])
    lib_node = Node(str(self.project / "lib/furble/Camera.cpp"))
    self.assertEqual(
        callback(lib_env, lib_node),
        ("object", lib_node.path, ["FURBLE_CONSOLE", ["LOG_LOCAL_LEVEL", "ESP_LOG_VERBOSE"]]),
    )
    for path in ("src/main.cpp", ".pio/libdeps/m5stack-core-debug/M5GFX/src/M5GFX.cpp"):
      node = Node(str(self.project / path))
      self.assertIs(callback(lib_env, node), node)
    self.assertEqual(lib_env["CPPDEFINES"], ["FURBLE_CONSOLE"])


if __name__ == "__main__":
  unittest.main()
