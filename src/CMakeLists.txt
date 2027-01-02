set(POWERD_CORE_SOURCES
    profilemodel.cpp
    profilemanager.cpp
    batterymonitor.cpp
    bluetoothactivity.cpp
    powersupplyobserver.cpp
    subsystemcontroller.cpp
    subsystempolicy.cpp
    workoutcontroller.cpp
    workouttrack.cpp
    workoutsummary.cpp
    userlifecyclecontroller.cpp
    sensorcontroller.cpp
    sensorcontrollerrouter.cpp
    sensorleasemanager.cpp
    audioleasemanager.cpp
    wakeleasemanager.cpp
    gnssreceiver.cpp
    sensorfwbackend.cpp
    sysfsbackend.cpp
    radiocontroller.cpp
    radioidlewatch.cpp
    buttonactions.cpp
    heartratestrap.cpp
    radiosyncscheduler.cpp
    bandcontroller.cpp
    systemcontroller.cpp
    automationengine.cpp
    activityclassifier.cpp
    healthstore.cpp
    sleepnights.cpp
    bandstepsimport.cpp
    mcuhistorysync.cpp
    healthmonitor.cpp
    phonehealth.cpp
    buscaller.cpp
    pairingwindow.cpp
    phonesearch.cpp
    phonesync.cpp
    mcedisplayadapter.cpp
    mcecompatibilitybridge.cpp
    kernelwakelock.cpp
    helperprobe.cpp
    renderdisplaybackend.cpp
    belugapanelstate.cpp
    displaybrightness.cpp
    displaycontroller.cpp
    touchquiesce.cpp
    unixsignalnotifier.cpp
    physicalinputreader.cpp
)

set(POWERD_CORE_HEADERS
    common.h
    monotonic.h
    profilemodel.h
    profilemanager.h
    batterymonitor.h
    bluetoothactivity.h
    powersupplyobserver.h
    subsystemcontroller.h
    subsystempolicy.h
    workoutcontroller.h
    workouttrack.h
    workoutsummary.h
    userlifecyclecontroller.h
    sensorcontroller.h
    sensorcontrollerrouter.h
    sensorleasemanager.h
    audioleasemanager.h
    wakeleasemanager.h
    gnssreceiver.h
    sensorfwbackend.h
    sysfsbackend.h
    radiocontroller.h
    radioidlewatch.h
    buttonactions.h
    heartratestrap.h
    radiosyncscheduler.h
    clocksettingswatcher.h
    bandcontroller.h
    systemcontroller.h
    automationengine.h
    activityclassifier.h
    healthstore.h
    sleepnights.h
    bandstepsimport.h
    mcuhistorysync.h
    healthmonitor.h
    phonehealth.h
    buscaller.h
    pairingwindow.h
    phonesearch.h
    phonesync.h
    mcedisplayadapter.h
    mcecompatibilitybridge.h
    kernelwakelock.h
    helperprobe.h
    displaybackend.h
    renderdisplaybackend.h
    belugapanelstate.h
    displaybrightness.h
    displaycontroller.h
    touchquiesce.h
    statefile.h
    unixsignalnotifier.h
    physicalinputreader.h
)

find_package(Threads REQUIRED)

add_library(powerd-core STATIC ${POWERD_CORE_SOURCES} ${POWERD_CORE_HEADERS})
# BAND treats a clock before the build day as not yet set. TIMESTAMP honours
# SOURCE_DATE_EPOCH, so reproducible builds stay reproducible.
string(TIMESTAMP POWERD_BUILD_EPOCH "%s" UTC)
target_compile_definitions(powerd-core PRIVATE
    POWERD_BUILD_EPOCH=${POWERD_BUILD_EPOCH})
target_link_libraries(powerd-core PUBLIC
    Qt5::Core Qt5::DBus Qt5::Network Threads::Threads
    ${SQLITE3_LIBRARIES})
target_include_directories(powerd-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${SQLITE3_INCLUDE_DIRS})

# Daemon executable
add_executable(bolide-powerd
    main.cpp
    dbusinterface.cpp
    dbusinterface.h
)
target_link_libraries(bolide-powerd PRIVATE powerd-core Qt5::Core Qt5::DBus)
install(TARGETS bolide-powerd DESTINATION ${CMAKE_INSTALL_BINDIR})

add_subdirectory(syncd)

# Binder client that reads the sensor-hub MCU history (steps, heart rate, sleep)
# for McuHistorySync. Plain C; it needs only the kernel binder uapi header.
add_executable(bolide-mcu-listen ${CMAKE_SOURCE_DIR}/tools/mcu/bolide_mcu_listen.c)
set_target_properties(bolide-mcu-listen PROPERTIES C_STANDARD 99)
target_compile_options(bolide-mcu-listen PRIVATE -Wall -Wextra)
install(TARGETS bolide-mcu-listen DESTINATION ${CMAKE_INSTALL_BINDIR})

# Prints fixes from the Android GNSS HAL for GnssReceiver. Host builds without
# libgbinder skip it.
pkg_check_modules(GBINDER libgbinder glib-2.0)
if(GBINDER_FOUND)
    add_executable(bolide-gnss ${CMAKE_SOURCE_DIR}/tools/gnss/bolide_gnss.c)
    set_target_properties(bolide-gnss PROPERTIES C_STANDARD 99)
    target_compile_options(bolide-gnss PRIVATE -Wall -Wextra)
    target_include_directories(bolide-gnss PRIVATE ${GBINDER_INCLUDE_DIRS})
    target_link_libraries(bolide-gnss PRIVATE ${GBINDER_LINK_LIBRARIES})
    install(TARGETS bolide-gnss DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# D-Bus config
install(FILES ${CMAKE_SOURCE_DIR}/data/org.bolideos.powerd.conf
    DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/dbus-1/system.d/)

# systemd service
install(FILES ${CMAKE_SOURCE_DIR}/data/bolide-powerd.service
    DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system/)

# D-Bus introspection XML
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/org.bolideos.powerd.xml
    DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/interfaces/)

# Default profiles data
install(FILES ${CMAKE_SOURCE_DIR}/data/default-profiles.json
    DESTINATION ${CMAKE_INSTALL_DATADIR}/bolide-powerd/)
