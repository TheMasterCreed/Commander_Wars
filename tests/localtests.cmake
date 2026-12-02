# Developer-only tests whose sources are not in the repository. The main build includes this file when it exists.
if (WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_options(CoordinatorAiTestCore INTERFACE $<$<CONFIG:Release>:-Wl,--strip-debug>)
endif()
target_sources(CoordinatorAiReplyPassTests PRIVATE
    tests/coordinator_ai/v510regressiontests.cpp
    tests/coordinator_ai/v511regressiontests.cpp
)
target_sources(${PROJECT_NAME} PRIVATE
    tests/arena/captureaccelerationprobe.cpp
    tests/arena/captureaccelerationprobe.h
)

set(ARENA_CAPTURE_ACCELERATION_RUN_DIR
    ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/capture_acceleration
)
file(MAKE_DIRECTORY ${ARENA_CAPTURE_ACCELERATION_RUN_DIR})
configure_file(
    tests/arena/fixtures/capture_acceleration_init.js
    ${ARENA_CAPTURE_ACCELERATION_RUN_DIR}/init.js
    COPYONLY
)
add_test(
    NAME ArenaCaptureAcceleration
    COMMAND ${CMAKE_COMMAND} -E env
        "COW_AI_ARENA_TEST=1"
        $<TARGET_FILE:${PROJECT_NAME}>
        --noUi
        --noAudio
        --spawnAiProcess 0
        --mods=
        --userPath ${ARENA_CAPTURE_ACCELERATION_RUN_DIR}/
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(ArenaCaptureAcceleration PROPERTIES TIMEOUT 120)
cow_set_arena_test_path(ArenaCaptureAcceleration)
