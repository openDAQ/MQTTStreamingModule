set(TEST_APP test_mqtt_client)

set(TEST_SOURCES test_app.cpp
                 test_mqtt_client_authentication.cpp
)

# Transport options need openDAQ 3.50
if (NOT ${REPO_OPTION_PREFIX}_SDK_3_40)
    list(APPEND TEST_SOURCES test_mqtt_client_transport.cpp)
endif()

add_executable(${TEST_APP} ${TEST_SOURCES})

target_link_libraries(${TEST_APP} PRIVATE ${OPENDAQ_SDK_TARGET_NAMESPACE}::opendaq_test_utils
                                          ${OPENDAQ_SDK_TARGET_NAMESPACE}::${OPENDAQ_SDK_TARGET_NAME}
                                          gtest
                                          mqtt_stream_module
)

# The module is linked and added to the instance in-process - no module folder is scanned
target_compile_definitions(${TEST_APP} PRIVATE OPENDAQ_SKIP_DLL_IMPORT)

set_target_properties(${TEST_APP} PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY $<TARGET_FILE_DIR:${TEST_APP}>)

if (MSVC)
    target_compile_options(${TEST_APP} PRIVATE /bigobj)
endif()

opendaq_target_pch(${TEST_APP}
    <opendaq/opendaq.h>
    <gtest/gtest.h>
)

# test_app.cpp defines main() and must stay its own translation unit.
set_source_files_properties(test_app.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
opendaq_target_unity_tests(${TEST_APP} BATCH_SIZE 4)

add_test(NAME ${TEST_APP}
         COMMAND $<TARGET_FILE_NAME:${TEST_APP}>
         WORKING_DIRECTORY $<TARGET_FILE_DIR:${TEST_APP}>
)
