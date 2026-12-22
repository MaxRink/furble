cmake_minimum_required(VERSION 3.20)

project(furble_sim LANGUAGES C CXX)

option(FURBLE_SIM_MQTT "Build the simulator's native libmosquitto transport" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(FURBLE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(FURBLE_DEP_ROOT
    "${FURBLE_ROOT}/.pio/libdeps/m5stick-s3"
    CACHE PATH "PlatformIO library cache used by the simulator")
set(FURBLE_LVGL_DIR "" CACHE PATH "LVGL 9 source directory")

set(M5GFX_DIR "${FURBLE_DEP_ROOT}/M5GFX")
set(M5UNIFIED_DIR "${FURBLE_DEP_ROOT}/M5Unified")

if(FURBLE_SIM_MQTT)
  find_path(FURBLE_MOSQUITTO_INCLUDE_DIR mosquitto.h)
  find_library(FURBLE_MOSQUITTO_LIBRARY NAMES mosquitto)
  set(FURBLE_IDF_JSON_DIR "$ENV{IDF_PATH}/components/json" CACHE PATH
      "ESP-IDF json component directory used by the optional simulator MQTT path")
  if(EXISTS "${FURBLE_IDF_JSON_DIR}/cJSON/cJSON.c"
     AND EXISTS "${FURBLE_IDF_JSON_DIR}/cJSON/cJSON.h")
    set(FURBLE_CJSON_INCLUDE_DIR "${FURBLE_IDF_JSON_DIR}/cJSON")
    set(FURBLE_CJSON_SOURCE "${FURBLE_IDF_JSON_DIR}/cJSON/cJSON.c")
  else()
    find_path(FURBLE_CJSON_INCLUDE_DIR cJSON.h)
    find_library(FURBLE_CJSON_LIBRARY NAMES cjson)
  endif()
  if(NOT FURBLE_MOSQUITTO_INCLUDE_DIR OR NOT FURBLE_MOSQUITTO_LIBRARY
     OR NOT FURBLE_CJSON_INCLUDE_DIR
     OR (NOT FURBLE_CJSON_SOURCE AND NOT FURBLE_CJSON_LIBRARY))
    message(FATAL_ERROR
            "FURBLE_SIM_MQTT requires libmosquitto and cJSON from IDF or installed packages; no dependency is bundled")
  endif()
endif()

if(NOT EXISTS "${M5GFX_DIR}/src/M5GFX.cpp")
  message(FATAL_ERROR "M5GFX was not found at ${M5GFX_DIR}")
endif()

if(NOT EXISTS "${M5UNIFIED_DIR}/src/M5Unified.cpp")
  message(FATAL_ERROR "M5Unified was not found at ${M5UNIFIED_DIR}")
endif()

if(NOT EXISTS "${FURBLE_DEP_ROOT}/TinyGPSPlus/src/TinyGPS++.cpp")
  message(FATAL_ERROR
          "TinyGPSPlus was not found at ${FURBLE_DEP_ROOT}/TinyGPSPlus")
endif()

# The managed component tracks the LVGL version pinned by src/idf_component.yml.
if(NOT FURBLE_LVGL_DIR)
  set(_lvgl_candidate "${FURBLE_ROOT}/managed_components/lvgl__lvgl")
  if(EXISTS "${_lvgl_candidate}/CMakeLists.txt")
    set(FURBLE_LVGL_DIR "${_lvgl_candidate}")
  endif()
endif()

if(NOT FURBLE_LVGL_DIR OR NOT EXISTS "${FURBLE_LVGL_DIR}/CMakeLists.txt")
  message(FATAL_ERROR
          "LVGL 9 was not found. Set -DFURBLE_LVGL_DIR=/path/to/lvgl__lvgl")
endif()

list(APPEND CMAKE_PREFIX_PATH
     "/opt/homebrew"
     "/opt/homebrew/opt/sdl2-compat"
     "/usr/local")
find_package(SDL2 CONFIG QUIET)

if(NOT TARGET SDL2::SDL2)
  add_library(furble_sdl INTERFACE)
  target_include_directories(
    furble_sdl
    INTERFACE
      "/opt/homebrew/include/SDL2"
      "/usr/local/include/SDL2")
  target_link_directories(furble_sdl INTERFACE "/opt/homebrew/lib"
                          "/usr/local/lib")
  target_link_libraries(furble_sdl INTERFACE SDL2)
  add_library(SDL2::SDL2 ALIAS furble_sdl)
endif()

# LVGL configuration for this build: the shared sim/lv_conf.h with the board
# sdkconfig's image cache size, a memory setting. Keep in step with
# sim/build.sh.
set(FURBLE_SIM_SDKCONFIG "${FURBLE_ROOT}/sdkconfig.m5stick-s3"
    CACHE FILEPATH "Board sdkconfig whose memory settings the simulator models")
file(STRINGS "${FURBLE_SIM_SDKCONFIG}" _lv_cache REGEX "^CONFIG_LV_CACHE_DEF_SIZE=")
string(REGEX REPLACE "^CONFIG_LV_CACHE_DEF_SIZE=" "" _lv_cache "${_lv_cache}")
if(_lv_cache STREQUAL "")
  set(_lv_cache 0)
endif()
file(READ "${CMAKE_CURRENT_LIST_DIR}/lv_conf.h" _lv_conf)
string(REGEX REPLACE "#define LV_CACHE_DEF_SIZE [0-9]+" "#define LV_CACHE_DEF_SIZE ${_lv_cache}"
       _lv_conf "${_lv_conf}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/lvgl-conf/lv_conf.h" CONTENT "${_lv_conf}"
     @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/lv_conf.h")

add_subdirectory("${FURBLE_LVGL_DIR}" "lvgl-build" EXCLUDE_FROM_ALL)
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE LV_LVGL_H_INCLUDE_SIMPLE
                                       LV_KCONFIG_IGNORE)
target_include_directories(lvgl BEFORE PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/lvgl-conf")
target_include_directories(lvgl PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
# LVGL's C library allocator is the device path (LV_STDLIB_CLIB). Route its
# three calls through the device allocation counter. Keep in step with
# sim/build.sh.
set_source_files_properties(
  "${FURBLE_LVGL_DIR}/src/stdlib/clib/lv_mem_core_clib.c"
  TARGET_DIRECTORY lvgl
  PROPERTIES COMPILE_DEFINITIONS
             "malloc=furble_sim_fw_malloc;realloc=furble_sim_fw_realloc;free=furble_sim_fw_free")

# The simulator module list is globbed so a new host-only file such as
# ui_buttons.cpp is compiled without a second source list to keep in sync. Its
# header is included by that translation unit and needs no separate entry.
file(GLOB SIM_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/*.cpp")
file(GLOB ICON_SOURCES CONFIGURE_DEPENDS "${FURBLE_ROOT}/components/icons/*.c")

# Keep this firmware source list in sync with sim/build.sh. FurbleMQTT.cpp is
# an empty translation unit unless FURBLE_MQTT is enabled.
set(FURBLE_SOURCES
    ${SIM_SOURCES}
    "${FURBLE_ROOT}/src/FurbleBoard.cpp"
    "${FURBLE_ROOT}/src/FurbleBootScreen.cpp"
    "${FURBLE_ROOT}/src/FurbleDisplay.cpp"
    "${FURBLE_ROOT}/src/FurbleLilyGo.cpp"
    "${FURBLE_ROOT}/src/FurbleLilyGoDevice.cpp"
    "${FURBLE_ROOT}/src/FurbleBootTimeline.cpp"
    "${FURBLE_ROOT}/src/FurbleCalibrate.cpp"
    "${FURBLE_ROOT}/src/FurbleCompanionAuth.cpp"
    "${FURBLE_ROOT}/tests/host/companion/companion_hmac.cpp"
    "${FURBLE_ROOT}/src/FurbleCompanionService.cpp"
    "${FURBLE_ROOT}/src/FurbleControl.cpp"
    "${FURBLE_ROOT}/src/FurbleDisplay.cpp"
    "${FURBLE_ROOT}/src/FurbleGPS.cpp"
    "${FURBLE_ROOT}/src/FurbleGPSText.cpp"
    "${FURBLE_ROOT}/src/FurbleGPSUbx.cpp"
    "${FURBLE_ROOT}/src/FurbleMemoryPressure.cpp"
    "${FURBLE_ROOT}/src/FurbleOTA.cpp"
    "${FURBLE_ROOT}/src/FurbleOTAAdmission.cpp"
    "${FURBLE_ROOT}/src/FurbleOTABoot.cpp"
    "${FURBLE_ROOT}/src/FurbleOTACommand.cpp"
    "${FURBLE_ROOT}/src/FurbleOTAHTTPS.cpp"
    "${FURBLE_ROOT}/src/FurbleOTAMQTT.cpp"
    "${FURBLE_ROOT}/src/FurbleOTAPartitionSink.cpp"
    "${FURBLE_ROOT}/src/FurbleOTAReplayStore.cpp"
    "${FURBLE_ROOT}/src/FurbleOTAStatus.cpp"
    "${FURBLE_ROOT}/src/FurbleIMU.cpp"
    "${FURBLE_ROOT}/src/FurblePower.cpp"
    "${FURBLE_ROOT}/src/FurbleProvision.cpp"
    "${FURBLE_ROOT}/src/FurbleSettings.cpp"
    "${FURBLE_ROOT}/src/FurbleNetworkSettings.cpp"
    "${FURBLE_ROOT}/src/FurbleSpinValue.cpp"
    "${FURBLE_ROOT}/src/FurbleTimeKeeper.cpp"
    "${FURBLE_ROOT}/src/FurbleTimeKeeperPolicy.cpp"
    "${FURBLE_ROOT}/src/FurbleTimezone.cpp"
    "${FURBLE_ROOT}/src/FurbleTimezoneGPS.cpp"
    "${FURBLE_ROOT}/src/FurbleUI.cpp"
    "${FURBLE_ROOT}/src/FurbleUIBulb.cpp"
    "${FURBLE_ROOT}/src/FurbleUIGesture.cpp"
    "${FURBLE_ROOT}/src/FurbleUIIntervalometer.cpp"
    "${FURBLE_ROOT}/lib/blowfish/Blowfish.cpp"
    "${FURBLE_ROOT}/lib/furble/BtDebugJournal.cpp"
    "${FURBLE_ROOT}/lib/furble/Camera.cpp"
    "${FURBLE_ROOT}/lib/furble/CameraList.cpp"
    "${FURBLE_ROOT}/lib/furble/CanonEOS.cpp"
    "${FURBLE_ROOT}/lib/furble/CanonEOSRemote.cpp"
    "${FURBLE_ROOT}/lib/furble/CanonEOSSmart.cpp"
    "${FURBLE_ROOT}/lib/furble/Device.cpp"
    "${FURBLE_ROOT}/lib/furble/DJIOsmo.cpp"
    "${FURBLE_ROOT}/lib/furble/FauxNY.cpp"
    "${FURBLE_ROOT}/lib/furble/Fujifilm.cpp"
    "${FURBLE_ROOT}/lib/furble/FujifilmBasic.cpp"
    "${FURBLE_ROOT}/lib/furble/FujifilmSecure.cpp"
    "${FURBLE_ROOT}/lib/furble/Lumix.cpp"
    "${FURBLE_ROOT}/lib/furble/Nikon.cpp"
    "${FURBLE_ROOT}/lib/furble/NikonBase.cpp"
    "${FURBLE_ROOT}/lib/furble/NikonRemote.cpp"
    "${FURBLE_ROOT}/lib/furble/NikonSmart.cpp"
    "${FURBLE_ROOT}/lib/furble/Ricoh.cpp"
    "${FURBLE_ROOT}/lib/furble/Scan.cpp"
    "${FURBLE_ROOT}/lib/furble/Sony.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/AdvertisementProtocol.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/CameraListProtocol.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/FujifilmProtocol.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/GpsCasic.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/GpsDemux.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/GpsQuectel.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/GpsText.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/GpsUbx.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/GpsUnicore.cpp"
    "${FURBLE_ROOT}/lib/furble/protocol/ProvisionTLV.cpp"
    "${FURBLE_ROOT}/lib/testing/nimble/MockNimBLE.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/FujifilmVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/RicohVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/CanonSmartVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/CanonRemoteVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/NikonRemoteVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/NikonSmartVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/SonyVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/LumixVirtualCamera.cpp"
    "${FURBLE_ROOT}/lib/testing/peer/DjiVirtualCamera.cpp"
    "${FURBLE_DEP_ROOT}/TinyGPSPlus/src/TinyGPS++.cpp"
    ${ICON_SOURCES}
    "${FURBLE_ROOT}/src/FurbleMQTT.cpp")

if(FURBLE_SIM_MQTT)
  if(FURBLE_CJSON_SOURCE)
    list(APPEND FURBLE_SOURCES "${FURBLE_CJSON_SOURCE}")
  endif()
endif()

file(GLOB M5GFX_SOURCES CONFIGURE_DEPENDS
     "${M5GFX_DIR}/src/*.cpp"
     "${M5GFX_DIR}/src/lgfx/Fonts/efont/*.c"
     "${M5GFX_DIR}/src/lgfx/Fonts/IPA/*.c"
     "${M5GFX_DIR}/src/lgfx/utility/*.c"
     "${M5GFX_DIR}/src/lgfx/v1/*.cpp"
     "${M5GFX_DIR}/src/lgfx/v1/misc/*.cpp"
     "${M5GFX_DIR}/src/lgfx/v1/panel/*.cpp"
     "${M5GFX_DIR}/src/lgfx/v1/platforms/sdl/*.cpp"
     "${M5GFX_DIR}/src/lgfx/v1/touch/*.cpp")
file(GLOB_RECURSE M5UNIFIED_SOURCES CONFIGURE_DEPENDS
     "${M5UNIFIED_DIR}/src/*.cpp")

# Memory-relevant sdkconfig subset of the modelled board, force-included into
# firmware and simulator sources only. Keep in step with sim/build.sh.
set(FURBLE_SIM_SDKCONFIG_HEADER "${CMAKE_CURRENT_BINARY_DIR}/sdkconfig_sim.h")
find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${FURBLE_ROOT}/tools/gen_sim_sdkconfig.py"
          "${FURBLE_SIM_SDKCONFIG}" "${FURBLE_SIM_SDKCONFIG_HEADER}"
  RESULT_VARIABLE _sdkconfig_result)
if(NOT _sdkconfig_result EQUAL 0)
  message(FATAL_ERROR "Could not generate ${FURBLE_SIM_SDKCONFIG_HEADER}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FURBLE_SIM_SDKCONFIG}"
                                                          "${FURBLE_ROOT}/tools/gen_sim_sdkconfig.py")
set_source_files_properties(${FURBLE_SOURCES} PROPERTIES COMPILE_OPTIONS
                            "-include;${FURBLE_SIM_SDKCONFIG_HEADER}")

add_executable(furble-sim ${FURBLE_SOURCES} ${M5GFX_SOURCES}
                           ${M5UNIFIED_SOURCES})

target_include_directories(
  furble-sim
  PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/lvgl-conf"
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/shim"
    "${FURBLE_ROOT}/include"
    "${FURBLE_ROOT}/components/icons"
    "${FURBLE_ROOT}/lib/preferences"
    "${FURBLE_ROOT}/lib/furble"
    "${FURBLE_ROOT}/lib/blowfish"
    "${FURBLE_ROOT}/lib/testing/nimble"
    "${FURBLE_ROOT}/lib/testing/peer"
    "${FURBLE_DEP_ROOT}/TinyGPSPlus/src"
    "${M5GFX_DIR}/src"
    "${M5UNIFIED_DIR}/src"
    "${FURBLE_LVGL_DIR}"
    "${FURBLE_LVGL_DIR}/..")

target_compile_definitions(
  furble-sim
  PRIVATE
    FURBLE_M5STICKS3
    FURBLE_RIG
    FURBLE_SIM
    FURBLE_VERSION=\"sim\"
    FURBLE_TEST_VERSION=1
    FURBLE_BATTERY_DEBUG=0
    M5GFX_SCALE=2
    M5GFX_BOARD=board_M5StickS3
    LV_CONF_INCLUDE_SIMPLE
    LV_LVGL_H_INCLUDE_SIMPLE
    LV_KCONFIG_IGNORE
    _THREAD_SAFE)

if(FURBLE_SIM_MQTT)
  target_compile_definitions(furble-sim PRIVATE FURBLE_MQTT=1 FURBLE_SIM_MQTT=1)
  target_include_directories(
    furble-sim PRIVATE "${FURBLE_MOSQUITTO_INCLUDE_DIR}" "${FURBLE_CJSON_INCLUDE_DIR}")
  target_link_libraries(furble-sim PRIVATE "${FURBLE_MOSQUITTO_LIBRARY}")
  if(FURBLE_CJSON_LIBRARY)
    target_link_libraries(furble-sim PRIVATE "${FURBLE_CJSON_LIBRARY}")
  endif()
endif()

target_compile_options(
  furble-sim
  PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_LIST_DIR}/shim/esp_log.h>"
    "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_LIST_DIR}/shim/esp_system.h>"
    "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_LIST_DIR}/shim/esp_heap_caps.h>"
    "$<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_LIST_DIR}/shim/freertos/FreeRTOS.h>")
target_link_libraries(furble-sim PRIVATE lvgl SDL2::SDL2)
# Export the executable's symbols so the stall watchdog's backtraces name
# functions instead of raw addresses. Matches -rdynamic in sim/build.sh.
set_target_properties(furble-sim PROPERTIES ENABLE_EXPORTS ON)

if(APPLE)
  target_link_libraries(furble-sim PRIVATE "-framework Cocoa")
  # Homebrew's sdl2 is sdl2-compat, which dlopens SDL3 from a library
  # initializer and shows a blocking "Fatal error! Cannot continue!" dialog
  # when that fails. Linking SDL3 directly makes dyld map it at launch, so the
  # dlopen reuses the loaded image and a real load failure ends the launch
  # with a dyld message on stderr instead of a dialog. Keep in step with
  # sim/build.sh.
  find_library(FURBLE_SDL3_LIBRARY SDL3 PATHS /opt/homebrew/lib /usr/local/lib
               NO_DEFAULT_PATH)
  if(FURBLE_SDL3_LIBRARY)
    # Link SDL3 after SDL2::SDL2. CMake emits LINK_OPTIONS before the
    # libraries, and ld64 binds an undefined symbol to the first input dylib
    # that exports it, so a -needed_library SDL3 ahead of SDL2 makes SDL2 API
    # calls (SDL_PollEvent and friends) resolve to SDL3. SDL3's SDL_Event is
    # 128 bytes against the 56 the SDL panel compiles against, so the poll
    # overruns that frame and __stack_chk_fail aborts with 134. Keep in step
    # with sim/build.sh.
    target_link_libraries(furble-sim PRIVATE
                          "-Wl,-needed_library,${FURBLE_SDL3_LIBRARY}")
  else()
    # A real SDL2 needs no SDL3. sdl2-compat without SDL3 would fail at
    # launch through that dialog, so stop at configure time.
    foreach(furble_sdl_dir /opt/homebrew/lib /usr/local/lib)
      if(EXISTS "${furble_sdl_dir}/libSDL2.dylib")
        file(REAL_PATH "${furble_sdl_dir}/libSDL2.dylib" furble_sdl2_real)
        if(furble_sdl2_real MATCHES "sdl2-compat")
          message(FATAL_ERROR
                  "${furble_sdl_dir}/libSDL2.dylib is sdl2-compat but no "
                  "libSDL3.dylib was found. Install SDL3 (brew install sdl3).")
        endif()
        break()
      endif()
    endforeach()
  endif()
endif()

# TinyGPSPlus ages readings against a global millis(). Suppress its host
# wall-clock fallback so sim/clock.cpp can supply the virtual one. __AVR__
# guards nothing else in that file. Keep this in step with sim/build.sh.
set_source_files_properties(
    "${FURBLE_DEP_ROOT}/TinyGPSPlus/src/TinyGPS++.cpp"
    PROPERTIES COMPILE_DEFINITIONS "__AVR__")
