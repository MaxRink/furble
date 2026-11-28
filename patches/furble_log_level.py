# Scope LOG_LOCAL_LEVEL to furble's own code (plans/347, Follow-up).
#
# build_src_flags reaches only src/. The project libraries under lib/ are
# PlatformIO libraries built from build_flags, so this middleware gives them the
# same LOG_LOCAL_LEVEL. ESP-IDF components and the libdeps libraries keep the
# sdkconfig CONFIG_LOG_MAXIMUM_LEVEL. Without the define in build_src_flags the
# script does nothing.
import os

Import("env")


def in_lib_dir(path, lib_dir):
  # realpath on both sides, so a symlinked checkout or a worktree still matches.
  return os.path.realpath(path).startswith(os.path.realpath(lib_dir) + os.sep)


level = [
  define
  for define in env.ParseFlags(env.subst("$SRC_BUILD_FLAGS"))["CPPDEFINES"]
  if isinstance(define, (list, tuple)) and define[0] == "LOG_LOCAL_LEVEL"
]

if level:
  lib_dir = env.GetProjectConfig().get("platformio", "lib_dir")

  def furble_lib_log_level(lib_env, node):
    if not in_lib_dir(node.srcnode().get_abspath(), lib_dir):
      return node
    # Return the object node, not the NodeList Object() builds: the ESP-IDF
    # builder's own middleware runs next and calls srcnode() on it. That node
    # is an FS.File, so with lib_archive = no, where BuildSources() wraps every
    # FS.File in env.Object() (platformio builder/tools/piobuild.py
    # BuildSources), it would hand Object() an object file, which this script
    # does not support. furble keeps the default lib_archive = yes, where
    # BuildLibrary() archives the nodes as they are.
    return lib_env.Object(node, CPPDEFINES=list(lib_env["CPPDEFINES"]) + level)[0]

  env.AddBuildMiddleware(furble_lib_log_level)
