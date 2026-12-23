set(furble_sources
    FurbleBoard.cpp
    FurbleBootScreen.cpp
    FurbleBootTimeline.cpp
    FurbleBtDebug.cpp
    FurbleCompanion.cpp
    FurbleCompanionAuth.cpp
    FurbleCompanionDebug.cpp
    FurbleCompanionCrypto.cpp
    FurbleCompanionIdentity.cpp
    FurbleCompanionService.cpp
    FurbleConsole.cpp
    FurbleControl.cpp
    FurbleCrashLog.cpp
    FurbleDisplay.cpp
    FurbleEthernet.cpp
    FurbleFeedback.cpp
    FurbleGPS.cpp
    FurbleGPSText.cpp
    FurbleGPSUbx.cpp
    FurbleGPX.cpp
    FurbleIMU.cpp
    FurbleIMUMotionBMI270.cpp
    FurbleIMUMotionMPU6886.cpp
    FurbleIR.cpp
    FurbleMemoryPressure.cpp
    FurbleOTA.cpp
    FurbleOTAAdmission.cpp
    FurbleOTABoot.cpp
    FurbleOTACommand.cpp
    FurbleOTAHTTPS.cpp
    FurbleOTAMQTT.cpp
    FurbleOTAPartitionSink.cpp
    FurbleOTAPartitionSinkESP.cpp
    FurbleOTAPartitionSinkArduino.cpp
    FurbleOTAReplayStore.cpp
    FurbleOTAReplayStoreNVS.cpp
    FurbleOTAStatus.cpp
    FurblePanels.cpp
    FurblePinShare.cpp
    FurblePlatform.cpp
    FurblePower.cpp
    FurbleProvision.cpp
    FurbleSD.cpp
    FurbleSettings.cpp
    FurbleNetworkSettings.cpp
    FurbleTimeKeeper.cpp
    FurbleTimeKeeperPolicy.cpp
    FurbleTimezone.cpp
    FurbleTimezoneGPS.cpp
    ../lib/furble/protocol/ProvisionTLV.cpp
    FurbleWiFi.cpp
    main.cpp)

# PlatformIO passes this profile through both a compiler define and a CMake
# argument. Keep the gate in the build system so a headless image never
# resolves LVGL or the icon component.
if(NOT FURBLE_NO_DISPLAY)
  list(APPEND furble_sources
       FurbleCalibrate.cpp
       FurbleSpinValue.cpp
       FurbleUI.cpp
       FurbleUIAudit.cpp
       FurbleUIBulb.cpp
       FurbleUIGesture.cpp
       FurbleUIIntervalometer.cpp)
endif()

# console and esp_driver_usb_serial_jtag are only referenced by the developer
# console. Nothing references them without FURBLE_CONSOLE, so the linker leaves
# them out and the release binaries are unchanged.
# esp_driver_spi is named because FurbleSD brings up a card's own SPI bus on a
# board whose slot is not on the panel bus (Board::SdWiring).
set(furble_private_requires
    console esp_driver_rmt esp_driver_sdspi esp_driver_spi esp_driver_usb_serial_jtag esp_pm fatfs sdmmc esp_wifi esp_netif esp_event nvs_flash lwip)
if(DEFINED FURBLE_MQTT AND FURBLE_MQTT)
  list(APPEND furble_sources FurbleMQTT.cpp)
  list(APPEND furble_private_requires mqtt json)
endif()
if(DEFINED FURBLE_WEBUI AND FURBLE_WEBUI)
  list(APPEND furble_sources FurbleWebUI.cpp)
  list(APPEND furble_private_requires esp_https_server json mbedtls)
endif()
if(FURBLE_ETHERNET)
  list(APPEND furble_private_requires
       esp_driver_gpio esp_driver_spi esp_eth esp_event esp_netif)
endif()

# The LilyGO family seam. The family facts, the board I/O, the shared I2C
# adapter and the AXP2101 rail-plan backend are one feature: a LilyGO image
# without them has no input, no PMIC and no panel bring-up. The profile macro
# reaches CMake as well as the compiler so the sources and their GPIO and I2C
# master requirements are resolved only for the three LilyGO envs.
# FurbleDisplay.cpp stays in the shared list above and compiles empty on every
# other image.
if(FURBLE_LILYGO)
  list(APPEND furble_sources
       FurbleAxpPower.cpp
       FurbleCst9217Port.cpp
       FurbleI2c.cpp
       FurbleLilyGo.cpp
       FurbleLilyGoDevice.cpp)
  list(APPEND furble_private_requires esp_driver_gpio esp_driver_i2c)
elseif(FURBLE_HAS_OWN_PANEL)
  list(APPEND furble_private_requires esp_driver_gpio)
endif()
# The T-Deck's battery divider on GPIO4 is read with the ESP-IDF ADC oneshot
# driver and curve-fitting calibration. Only the T-Deck profile passes
# FURBLE_BATTERY_ADC, so the other images never resolve the component.
if(FURBLE_BATTERY_ADC)
  list(APPEND furble_private_requires esp_adc)
endif()
# lib/hal holds the pure chip drivers (plans/322). It is a private include so
# no public header pulls a register driver into the exported interface, and it
# is named here so the firmware include path does not depend on PlatformIO's
# discovery of lib/hal as a library.
set(furble_hal_include "${CMAKE_CURRENT_LIST_DIR}/../lib/hal")

if(FURBLE_NO_DISPLAY)
  idf_component_register(SRCS ${furble_sources}
                         PRIV_INCLUDE_DIRS ${furble_hal_include}
                         PRIV_REQUIRES ${furble_private_requires} esp_hw_support)
else()
  idf_component_register(SRCS ${furble_sources}
                         PRIV_INCLUDE_DIRS ${furble_hal_include}
                         PRIV_REQUIRES ${furble_private_requires} esp_hw_support
                         REQUIRES icons)
endif()
