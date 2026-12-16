# Protocol encoding of the DSO-6082BE, checked against byte sequences recorded from the Hantek SDK.
# Needs no scope and no USB.
add_executable(test_dso6082
    test_dso6082.cpp
    ${CMAKE_SOURCE_DIR}/openhantek/src/hantekprotocol/dso6082.cpp
)
target_include_directories(test_dso6082 PRIVATE ${CMAKE_SOURCE_DIR}/openhantek/src)
target_link_libraries(test_dso6082 PRIVATE Qt6::Test)
set_target_properties(test_dso6082 PROPERTIES AUTOMOC ON)
add_test(NAME dso6082_protocol COMMAND test_dso6082)

# The same protocol code against a real DSO-6082BE through ScopeDevice, as OpenHantek uses it.
# Skipped when no scope with loaded firmware is connected (load it with OpenHantek or
# utils/dso6082be/run_hardware_tests.sh). Linux/macOS only (libusb from the system).
if(NOT MSVC)
    find_package(libusb REQUIRED)
    set(SRC ${CMAKE_SOURCE_DIR}/openhantek/src)
    add_executable(test_dso6082_hardware
        test_dso6082_hardware.cpp
        ${SRC}/hantekprotocol/dso6082.cpp
        ${SRC}/hantekdso/dso6082device.cpp
        ${SRC}/hantekprotocol/controlcommand.cpp
        ${SRC}/hantekprotocol/controlStructs.cpp
        ${SRC}/hantekdso/controlspecification.cpp
        ${SRC}/hantekdso/dsomodel.cpp
        ${SRC}/hantekdso/modelregistry.cpp
        ${SRC}/usb/scopedevice.cpp
    )
    target_include_directories(test_dso6082_hardware PRIVATE ${SRC} ${SRC}/hantekdso ${LIBUSB_INCLUDE_DIRS})
    target_link_libraries(test_dso6082_hardware PRIVATE Qt6::Test ${LIBUSB_LIBRARIES})
    set_target_properties(test_dso6082_hardware PROPERTIES AUTOMOC ON)
    add_test(NAME dso6082_hardware COMMAND test_dso6082_hardware)
endif()
