# Scope LOG_LOCAL_LEVEL to furble's own code (plans/347, Follow-up).
#
# build_src_flags reaches only src/. The project libraries under lib/ are
# PlatformIO libraries built from build_flags, so this middleware gives them the
# same LOG_LOCAL_LEVEL. ESP-IDF components and the libdeps libraries keep the
# sdkconfig CONFIG_LOG_MAXIMUM_LEVEL. Without the define in build_src_flags the
# script does nothing.
import os

Import("env")

level = [
  define
  for define in env.ParseFlags(env.subst("$SRC_BUILD_FLAGS"))["CPPDEFINES"]
  if isinstance(define, (list, tuple)) and define[0] == "LOG_LOCAL_LEVEL"
]

if level:
  lib_dir = os.path.join(env.subst("$PROJECT_DIR"), "lib") + os.sep

  def furble_lib_log_level(lib_env, node):
    if not node.srcnode().get_abspath().startswith(lib_dir):
      return node
    return lib_env.Object(node, CPPDEFINES=list(lib_env["CPPDEFINES"]) + level)[0]

  env.AddBuildMiddleware(furble_lib_log_level)
