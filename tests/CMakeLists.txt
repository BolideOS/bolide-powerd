# Pass source dir to tests so they can find data files
add_definitions(-DCMAKE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

add_executable(tst_profilemodel tst_profilemodel.cpp)
target_link_libraries(tst_profilemodel Qt5::Test powerd-core)
add_test(NAME tst_profilemodel COMMAND tst_profilemodel)

add_executable(tst_profilemanager tst_profilemanager.cpp)
target_link_libraries(tst_profilemanager Qt5::Test powerd-core)
add_test(NAME tst_profilemanager COMMAND tst_profilemanager)

add_executable(tst_batterymonitor tst_batterymonitor.cpp)
target_link_libraries(tst_batterymonitor Qt5::Test powerd-core)
add_test(NAME tst_batterymonitor COMMAND tst_batterymonitor)

add_executable(tst_controllers tst_controllers.cpp)
target_link_libraries(tst_controllers Qt5::Test powerd-core)
add_test(NAME tst_controllers COMMAND tst_controllers)

add_executable(tst_phonehealth tst_phonehealth.cpp)
target_link_libraries(tst_phonehealth Qt5::Test powerd-core)
add_test(NAME tst_phonehealth COMMAND tst_phonehealth)

find_program(DBUS_RUN_SESSION dbus-run-session)

add_executable(tst_phonesync tst_phonesync.cpp)
target_link_libraries(tst_phonesync Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_phonesync
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_phonesync>)
endif()

add_executable(tst_syncprotocol tst_syncprotocol.cpp)
target_link_libraries(tst_syncprotocol Qt5::Test syncd-core)
add_test(NAME tst_syncprotocol COMMAND tst_syncprotocol)

add_executable(tst_syncservice tst_syncservice.cpp)
target_link_libraries(tst_syncservice Qt5::Test syncd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_syncservice
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_syncservice>)
endif()

add_executable(tst_sensorfwdbus tst_sensorfwdbus.cpp)
target_link_libraries(
    tst_sensorfwdbus Qt5::Test Qt5::DBus Qt5::Network powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_sensorfwdbus
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_sensorfwdbus>)
else()
    message(WARNING "dbus-run-session not found; tst_sensorfwdbus is not registered")
endif()

add_executable(tst_automationengine tst_automationengine.cpp)
target_link_libraries(tst_automationengine Qt5::Test powerd-core)
add_test(NAME tst_automationengine COMMAND tst_automationengine)

add_executable(tst_sensorleases tst_sensorleases.cpp)
target_link_libraries(tst_sensorleases Qt5::Test powerd-core)
add_test(NAME tst_sensorleases COMMAND tst_sensorleases)

add_executable(tst_healthmonitor tst_healthmonitor.cpp)
target_link_libraries(tst_healthmonitor Qt5::Test powerd-core)
add_test(NAME tst_healthmonitor COMMAND tst_healthmonitor)

add_executable(tst_healthsummary tst_healthsummary.cpp)
target_link_libraries(tst_healthsummary Qt5::Test powerd-core)
add_test(NAME tst_healthsummary COMMAND tst_healthsummary)

add_executable(tst_bandstepsimport tst_bandstepsimport.cpp)
target_link_libraries(tst_bandstepsimport Qt5::Test powerd-core)
add_test(NAME tst_bandstepsimport COMMAND tst_bandstepsimport)

add_executable(tst_mcuhistorysync tst_mcuhistorysync.cpp)
target_link_libraries(tst_mcuhistorysync Qt5::Test powerd-core)
add_test(NAME tst_mcuhistorysync COMMAND tst_mcuhistorysync)

add_executable(tst_workoutsummary tst_workoutsummary.cpp)
target_link_libraries(tst_workoutsummary Qt5::Test powerd-core)
add_test(NAME tst_workoutsummary COMMAND tst_workoutsummary)

add_executable(tst_gnss tst_gnss.cpp)
target_link_libraries(tst_gnss Qt5::Test powerd-core)
add_test(NAME tst_gnss COMMAND tst_gnss)

add_executable(tst_workoutcontroller tst_workoutcontroller.cpp
    ${CMAKE_SOURCE_DIR}/src/dbusinterface.cpp)
target_link_libraries(tst_workoutcontroller Qt5::Test Qt5::DBus powerd-core)
add_test(NAME tst_workoutcontroller COMMAND tst_workoutcontroller)

add_executable(tst_userlifecycle tst_userlifecycle.cpp)
target_link_libraries(tst_userlifecycle Qt5::Test powerd-core)
add_test(NAME tst_userlifecycle COMMAND tst_userlifecycle)

add_executable(tst_subsystems tst_subsystems.cpp)
target_link_libraries(tst_subsystems Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_subsystems
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_subsystems>)
else()
    add_test(NAME tst_subsystems COMMAND tst_subsystems)
endif()

add_executable(tst_radiosyncscheduler tst_radiosyncscheduler.cpp)
target_link_libraries(tst_radiosyncscheduler Qt5::Test powerd-core)
add_test(NAME tst_radiosyncscheduler COMMAND tst_radiosyncscheduler)

add_executable(tst_bandcontroller tst_bandcontroller.cpp)
target_link_libraries(tst_bandcontroller Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_bandcontroller
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_bandcontroller>)
else()
    add_test(NAME tst_bandcontroller COMMAND tst_bandcontroller)
endif()

add_executable(tst_heartratestrap tst_heartratestrap.cpp)
target_link_libraries(tst_heartratestrap Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_heartratestrap
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_heartratestrap>)
endif()

add_executable(tst_wakelease tst_wakelease.cpp)
target_link_libraries(tst_wakelease Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_wakelease
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_wakelease>)
else()
    add_test(NAME tst_wakelease COMMAND tst_wakelease)
endif()

add_executable(tst_dbusinterface tst_dbusinterface.cpp
    ${CMAKE_SOURCE_DIR}/src/dbusinterface.cpp)
target_link_libraries(tst_dbusinterface Qt5::Test Qt5::DBus powerd-core)
target_include_directories(tst_dbusinterface PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME tst_dbusinterface COMMAND tst_dbusinterface)

add_executable(tst_displaycontroller tst_displaycontroller.cpp
    ${CMAKE_SOURCE_DIR}/src/dbusinterface.cpp)
target_link_libraries(tst_displaycontroller Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_displaycontroller
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_displaycontroller>)
else()
    add_test(NAME tst_displaycontroller COMMAND tst_displaycontroller)
endif()

add_executable(tst_rendererhandoff tst_rendererhandoff.cpp
    ${CMAKE_SOURCE_DIR}/src/dbusinterface.cpp)
target_link_libraries(tst_rendererhandoff Qt5::Test powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_rendererhandoff
        COMMAND ${DBUS_RUN_SESSION} -- ${CMAKE_CROSSCOMPILING_EMULATOR}
            $<TARGET_FILE:tst_rendererhandoff>)
else()
    message(WARNING "dbus-run-session not found; tst_rendererhandoff is not registered")
endif()

add_executable(tst_mcecompat tst_mcecompat.cpp)
target_link_libraries(tst_mcecompat Qt5::Test Qt5::DBus powerd-core)
if(DBUS_RUN_SESSION)
    add_test(NAME tst_mcecompat
        COMMAND ${DBUS_RUN_SESSION} -- $<TARGET_FILE:tst_mcecompat>)
else()
    message(WARNING "dbus-run-session not found; tst_mcecompat is not registered")
endif()

add_executable(tst_unixsignals tst_unixsignals.cpp)
target_link_libraries(tst_unixsignals Qt5::Core powerd-core)
add_test(NAME tst_unixsignals COMMAND tst_unixsignals)
