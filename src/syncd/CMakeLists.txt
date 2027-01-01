# bolide-syncd: runs for one sync with the phone, see the README. All but the
# parts that need the watch's own libraries is a library the tests can use.
add_library(syncd-core STATIC
    bluezlink.cpp
    bluezlink.h
    contactsink.cpp
    contactsink.h
    framer.cpp
    framer.h
    gattadaptors.h
    gattserver.cpp
    gattserver.h
    hcilinks.cpp
    hcilinks.h
    linkchannel.cpp
    linkchannel.h
    microcorechannel.cpp
    microcorechannel.h
    notificationsink.cpp
    notificationsink.h
    powerdclient.cpp
    powerdclient.h
    privatefile.cpp
    privatefile.h
    sessiontracker.cpp
    sessiontracker.h
    snapshotsink.h
    syncservice.cpp
    syncservice.h
    syncstate.cpp
    syncstate.h
)
target_link_libraries(syncd-core PUBLIC Qt5::Core Qt5::DBus)
target_include_directories(syncd-core
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${CMAKE_SOURCE_DIR}/src)

# Host builds without the calendar and time libraries skip the program.
find_package(KF5CalendarCore QUIET)
pkg_check_modules(MKCAL libmkcal-qt5)
pkg_check_modules(TIMED timed-qt5)
if(KF5CalendarCore_FOUND AND MKCAL_FOUND AND TIMED_FOUND)
    add_library(syncd-calendar STATIC phonecalendar.cpp phonecalendar.h)
    target_include_directories(syncd-calendar PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR} PRIVATE ${MKCAL_INCLUDE_DIRS})
    target_link_libraries(syncd-calendar PUBLIC
        Qt5::Core ${MKCAL_LIBRARIES} KF5::CalendarCore)

    add_executable(bolide-syncd main.cpp systemclock.cpp systemclock.h
        ../unixsignalnotifier.cpp ../unixsignalnotifier.h)
    target_include_directories(bolide-syncd PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${TIMED_INCLUDE_DIRS})
    target_link_libraries(bolide-syncd PRIVATE
        syncd-core syncd-calendar ${TIMED_LIBRARIES})
    install(TARGETS bolide-syncd DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES ${CMAKE_SOURCE_DIR}/data/bolide-syncd.service
        DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system/)
endif()
