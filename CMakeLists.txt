cmake_minimum_required (VERSION 3.19.0)
project (Commander_Wars LANGUAGES CXX C)

# Delegate to the standalone tests project when configuring a tests-only build
# (used by the desktop-tests-debug preset to build into build_tests/).
if (COW_BUILD_TESTS_ONLY)
    enable_testing()
    add_subdirectory(tests)
    return()
endif()

# Information for building commander wars on other platforms
# 1. make sure the CMAKE_PREFIX_PATH targets to the correct qt installation
# 2. make sure the LIBRARY_PATH targets the library folder of qt e.g. LD_LIBRARY_PATH=$HOME/Qt/5.15.2/gcc_64/lib
# 3. make sure that -DOPENSSL_ROOT_DIR= targets your local openssl installation e.g. -DOPENSSL_ROOT_DIR=D:/Qt/Tools/OpenSSL

# Special Information for Android
# ANDROID_NATIVE_API_LEVEL needs to be at least 26 when audio support is enabled.
# NDK Version needs to be: 21.3.6528147 -> This needs to be matched exactly

# Find includes in corresponding build directories
set(CMAKE_INCLUDE_CURRENT_DIR ON)

# set tool chain info
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Instruct CMake to run moc automatically when needed.
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)
option(OPENSSL_USE_STATIC_LIBS "you may disable linking static against openssl but it's not recommended. The installation process won't deploy the libs." TRUE)
option(OPENSSL_MSVC_STATIC_RT "you may disable linking static against openssl but it's not recommended. The installation process won't deploy the libs." TRUE)
option(AUDIOSUPPORT "enables audio support for the game and compiles music/sound into the exe" ON)
option(GRAPHICSUPPORT "enables sprites for the game and compiles them into the exe" ON)
option(PRECOMPILEDOPENSSL "if the openssl are precompiled libs or or package exists" OFF)
option(USEAPPCONFIGPATH "use the system location for saving data, instead of the working directory" OFF)
option(DEPLOY_RESOURCES_AS_FOLDER "if files should be compiled into the exe or deployed as folder" OFF)
option(UPDATESUPPORT "Enables the automatic updater for the game which updates to the latest github version should be turned off for local builds not supported for android" OFF)
option(DEFAULTAIPIPE "If the system should use a separate process for the ai as default variant. Disable it for system that can't launch the same exe twice e.g. android." ON)
option(PRECOMPILED_HEADERS "Whether to use precompiled headers to speed up compilation. This can make precompiled headers less effective." ON)
option(ENABLE_UBSAN "Enable Undefined Behavior Sanitizer (Linux/GCC only)" OFF)
option(ENABLE_ASAN "Enable Address Sanitizer for memory leak detection (Linux/GCC only)" OFF)
option(ENABLE_VALGRIND "Enable Valgrind instrumentation for memory debugging (Linux/GCC only)" OFF)
option(BUILD_TESTING "Builds the game as test variant" OFF)
option(COW_CREEDFISH_COACH "Enable dev-only offline Creedfish Coach overlay and telemetry" OFF)
option(SCRIPTSOURCESUPPORT "Exposes script function source text to JS. Needs the QtQml private headers and is disabled when they are missing" ON)

set(UPDATE_FILE "Commander_Wars-Win10_x64"  CACHE STRING "UPDATE File")
###################################################################################
# show configuration
###################################################################################

get_filename_component(CXX_COMPILER_PATH "${CMAKE_CXX_COMPILER}" DIRECTORY)
get_filename_component(C_COMPILER_PATH "${CMAKE_C_COMPILER}" DIRECTORY)
message("Prefix Path: ${CMAKE_PREFIX_PATH}")
message("Module Path: ${CMAKE_MODULE_PATH}")
message("Qt-Host-Path: ${QT_HOST_PATH}")
message("Qt-Dir: ${Qt6_DIR}")
message("Qt-Tools Path: ${Qt6CoreTools_DIR}")
message("C-Compiler Path: ${C_COMPILER_PATH}")
message("C-Compiler: ${CMAKE_C_COMPILER}")
message("C++-Compiler Path: ${CXX_COMPILER_PATH}")
message("C++-Compiler: ${CMAKE_CXX_COMPILER}")
message("CFlags: ${CMAKE_C_FLAGS}")
message("CXX Flags: ${CMAKE_CXX_FLAGS}")
message("CMake Systemname: ${CMAKE_SYSTEM_NAME}")
message("CMake Binary dir: ${CMAKE_CURRENT_BINARY_DIR}")
message("OpenSsL-Dir:" ${OPENSSL_ROOT_DIR})
message("Toolchain-file: ${CMAKE_TOOLCHAIN_FILE}")
if("${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
    message("SDK: ${ANDROID_SDK_ROOT}")
    message("NDK: ${ANDROID_NDK}")
    message("STL: ${ANDROID_STL}")
endif()


###################################################################################
# Find external libs
###################################################################################
find_package(Qt6 COMPONENTS Core REQUIRED)
find_package(Qt6 COMPONENTS Qml REQUIRED)
find_package(Qt6 COMPONENTS Network REQUIRED)
find_package(Qt6 COMPONENTS Gui REQUIRED)
find_package(Qt6 COMPONENTS Widgets REQUIRED)
find_package(Qt6 COMPONENTS Xml REQUIRED)
find_package(Qt6 COMPONENTS Sql REQUIRED)
if (SCRIPTSOURCESUPPORT)
    # Qt 6.10+ splits QmlPrivate into its own package; Qt 6.8 ships it inside Qt6::Qml.
    find_package(Qt6 COMPONENTS QmlPrivate QUIET)
endif()
if (GRAPHICSUPPORT)
    find_package(Qt6 COMPONENTS OpenGL REQUIRED)
endif()

if(NOT "${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
    find_package(Qt6 COMPONENTS LinguistTools REQUIRED)
endif()
# Retrieve the absolute path to qmake and then use that path to find
# the binaries
get_target_property(_qmake_executable Qt6::qmake IMPORTED_LOCATION)
get_filename_component(_qt_bin_dir "${_qmake_executable}" DIRECTORY)
if(NOT DEFINED QT_VERSION)
    find_program(QMAKE_EXE NAMES qmake)
    execute_process(COMMAND ${QMAKE_EXE} -query QT_VERSION OUTPUT_VARIABLE QT_VERSION)
endif()
message("Qt-Version: ${QT_VERSION}")
if(Qt6Core_VERSION VERSION_LESS "6.5.0")
    add_compile_definitions(Qt_6_5=Qt_6_4)
endif()

if ("${CMAKE_SYSTEM_NAME}" STREQUAL "Windows")
    find_program(WINDEPLOYQT_EXECUTABLE windeployqt HINTS "${_qt_bin_dir}")
    find_program(ADDR_2_LINE addr2line)
    message("addr2Line: ${ADDR_2_LINE}")
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Darwin")
    find_program(MACDEPLOYQT_EXECUTABLE macdeployqt HINTS "${_qt_bin_dir}")
endif()

if (SCRIPTSOURCESUPPORT)
    # distro packages may ship Qt6::QmlPrivate without the headers it points at
    find_file(QTQML_PRIVATE_HEADER qv4function_p.h
        PATHS ${Qt6Qml_INCLUDE_DIRS}
        PATH_SUFFIXES "${Qt6Qml_VERSION}/QtQml/private"
        NO_DEFAULT_PATH
    )
    if (QTQML_PRIVATE_HEADER)
        message("Building with script source support")
        add_definitions(
            -DSCRIPTSOURCESUPPORT
        )
    else()
        message(WARNING "QtQml private headers not found, building without script source support")
        set(SCRIPTSOURCESUPPORT OFF)
    endif()
endif()

if(GRAPHICSUPPORT)
    message("Building with OpenGl")
else()
    message("Building without UI")
endif()

if (USEAPPCONFIGPATH)
    message("Building with user config path")
else()
    message("Building without user config path")
endif()

###################################################################################
# General version information (android packaging)
###################################################################################

set(COW_ANDROID_VERSION_NAME "0.40.1-main")
set(COW_ANDROID_VERSION_CODE "73")

###################################################################################
# Shared sources, libs and flags (also used by the tests project)
###################################################################################
set(COW_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
include(CommanderWarsSources.cmake)

##############################################################################
# Resources files #
##############################################################################
########################################

if (NOT DEPLOY_RESOURCES_AS_FOLDER)
    message("Using compiled resources")

    if (GRAPHICSUPPORT AND AUDIOSUPPORT)
        qt_add_big_resources(${PROJECT_NAME}_Resource_SRCS
            "general.qrc"
            "sprites.qrc"
            "music.qrc"
            "sound.qrc"
        )
    elseif(AUDIOSUPPORT)
        qt_add_big_resources(${PROJECT_NAME}_Resource_SRCS
            "general.qrc"
            "music.qrc"
            "sound.qrc"
        )
    elseif(GRAPHICSUPPORT)
        qt_add_big_resources(${PROJECT_NAME}_Resource_SRCS
            "general.qrc"
            "sprites.qrc"
        )
    else()
        qt_add_big_resources(${PROJECT_NAME}_Resource_SRCS
            "general.qrc"
        )
    endif()
else()
    message("Deploying resources as folder")
    add_definitions(-DDEPLOY_RESOURCES_AS_FOLDER)
endif()

qt_add_resources(${PROJECT_NAME}_Resource_SRCS "core.qrc") # These files are always deployed using QRCs.

##############################################################################
# This section finds all resources so they can be linked to a rcc file later #
##############################################################################
# this sections adds custom targets to view resources in the ide which don't work with qt-creators ide creation
FILE(GLOB_RECURSE ResourceFiles RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "*.qrc")
FILE(GLOB_RECURSE TS_FILES RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "translation/*.ts")
FILE(GLOB_RECURSE TestScripts "_test/*.*")

add_custom_target(Resources SOURCES
    ${ResourceFiles}
    ${TS_FILES})

add_custom_target(Test SOURCES
    ${TestScripts}
    )

##############################################################
# Linking and executable section                             #
##############################################################

if (GRAPHICSUPPORT)
    SET(WIN_ICON distribution/res/ICON.rc)
else()
    SET(WIN_ICON distribution/res/ICON_SERVER.rc)
endif()

qt_add_executable(${PROJECT_NAME} MANUAL_FINALIZATION
    main.cpp
    ${${PROJECT_NAME}_OXYGINE_SRCS}
    ${${PROJECT_NAME}_SRCS}
    ${${PROJECT_NAME}_Resource_SRCS}
    ${${PROJECT_NAME}_OS_SRCS}
    ${${PROJECT_NAME}_SmtpClient_SRCS}
    ${${PROJECT_NAME}_OpenNN_SRCS}
    ${${PROJECT_NAME}_UPDATE_SRCS}
    ${${PROJECT_NAME}_AUDIO_SRCS}
    ${WIN_ICON}
)

if (COW_CREEDFISH_COACH)
    target_compile_definitions(${PROJECT_NAME} PRIVATE COW_CREEDFISH_COACH)
    target_sources(${PROJECT_NAME} PRIVATE
        ${COW_ROOT_DIR}/ai/coordinator/creedfishcoach.h
        ${COW_ROOT_DIR}/ai/coordinator/creedfishcoach.cpp
        ${COW_ROOT_DIR}/ai/coordinator/creedfishcoachdiag.h
        ${COW_ROOT_DIR}/ai/coordinator/creedfishcoachdiag.cpp
    )
endif()

if (BUILD_TESTING)
    # QJSEngine has no QML module imports; scanning archived run trees adds no dependencies.
    set_property(TARGET ${PROJECT_NAME} PROPERTY QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
    enable_testing()
    function(cow_set_arena_test_path testName)
        if ("${CMAKE_SYSTEM_NAME}" STREQUAL "Windows")
            set(testRuntimePath "${_qt_bin_dir};${CXX_COMPILER_PATH};$ENV{PATH}")
            string(REPLACE ";" "\\;" testRuntimePath "${testRuntimePath}")
            set_tests_properties(${testName} PROPERTIES
                ENVIRONMENT "PATH=${testRuntimePath}"
            )
        endif()
    endfunction()

    add_executable(CoordinatorAiRandomTests
        tests/coordinator_ai/airandomtests.cpp
        ai/airandom.cpp
        ai/airandom.h
    )
    target_include_directories(CoordinatorAiRandomTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiRandomTests PRIVATE Qt6::Core)
    set_target_properties(CoordinatorAiRandomTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(NAME CoordinatorAiRandomTests COMMAND CoordinatorAiRandomTests)
    cow_set_arena_test_path(CoordinatorAiRandomTests)

    add_executable(CoordinatorAiCommonTests
        tests/coordinator_ai/coordinatorcommontests.cpp
    )
    target_include_directories(CoordinatorAiCommonTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(CoordinatorAiCommonTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(NAME CoordinatorAiCommonTests COMMAND CoordinatorAiCommonTests)
    cow_set_arena_test_path(CoordinatorAiCommonTests)

    add_executable(CoordinatorAiEconomicLedgerTests
        tests/coordinator_ai/economicledgertests.cpp
    )
    target_include_directories(CoordinatorAiEconomicLedgerTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(CoordinatorAiEconomicLedgerTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiEconomicLedgerTests
        COMMAND CoordinatorAiEconomicLedgerTests
    )
    cow_set_arena_test_path(CoordinatorAiEconomicLedgerTests)

    add_executable(CoordinatorAiTerminalValueTests
        tests/coordinator_ai/terminalvaluetests.cpp
    )
    target_include_directories(CoordinatorAiTerminalValueTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(CoordinatorAiTerminalValueTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiTerminalValueTests
        COMMAND CoordinatorAiTerminalValueTests
    )
    cow_set_arena_test_path(CoordinatorAiTerminalValueTests)

    add_executable(CoordinatorAiOwnershipScheduleTests
        tests/coordinator_ai/economicledgertests.cpp
    )
    target_include_directories(CoordinatorAiOwnershipScheduleTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(CoordinatorAiOwnershipScheduleTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiOwnershipScheduleTests
        COMMAND CoordinatorAiOwnershipScheduleTests
    )
    cow_set_arena_test_path(CoordinatorAiOwnershipScheduleTests)

    set(COORDINATOR_AI_TEST_CORE_SRCS
        ai/coordinator/bundleassignmentcore.cpp
        ai/coordinator/turnplan.cpp
        ai/coordinator/refinementledger.cpp
        ai/coordinator/combatmath.cpp
        ai/coordinator/propertystock.cpp
        ai/coordinator/replyprediction.cpp
        ai/coordinator/opentacticalrefinement.cpp
        ai/coordinator/replypassevaluation.cpp
        ai/coordinator/ownactionmeasurement.cpp
        ai/coordinator/capturedangerdecisions.cpp
        ai/coordinator/capturedanger.cpp
        ai/coordinator/combatforecast.cpp
        ai/coordinator/attackopportunityfield.cpp
        ai/coordinator/mobilityfield.cpp
        ai/coordinator/propertystocksequential.cpp
        ai/coordinator/packingdualcertificate.cpp
        ai/coordinator/sequentialthreshold.cpp
        ai/coordinator/sequentialpackingcertificate.cpp
        ai/coordinator/replypass.cpp
        ai/coordinator/propertystockpricing.cpp
        ai/coordinator/decisiontrace.cpp
        ai/coordinator/unifiedthreadpool.cpp
        ai/coordinator/unifiedproduction.cpp
        ai/coordinator/unifiedproduction_precompute.cpp
        ai/coordinator/unifiedproduction_mobility.cpp
        ai/coordinator/unifiedproduction_combat.cpp
        ai/coordinator/unifiedproduction_roles.cpp
        ai/coordinator/unifiedproduction_search.cpp
        ai/coordinator/unifiedspecialactions.cpp
        ai/coordinator/unifiedteamvalue.cpp
        ai/coordinator/unifiedteamvalue_paths.cpp
        ai/coordinator/unifiedteamvalue_combat.cpp
        ai/coordinator/unifiedteamvalue_forward.cpp
        ai/coordinator/unifiedteamvalue_stock.cpp
        ai/coordinator/unifiedteamvalue_transport.cpp
        ai/coordinator/unifiedteamsearch.cpp
        ai/coordinator/unifiedteamsearch_descent.cpp
        ai/coordinator/unifiedteamsearch_vacate.cpp
        ai/coordinator/unifiedteamsearch_waves.cpp
        ai/coordinator/masterplanhandoff.cpp
        ai/coordinator/masterassignmentproblem.cpp
        ai/coordinator/masterassignmentfuture.cpp
        ai/coordinator/masterplanpricing.cpp
    )
    add_library(CoordinatorAiTestCore STATIC ${COORDINATOR_AI_TEST_CORE_SRCS})
    target_compile_definitions(CoordinatorAiTestCore PUBLIC COW_COORDINATED_REFINEMENT_TESTING)
    target_compile_options(CoordinatorAiTestCore PUBLIC -g1)
    target_include_directories(CoordinatorAiTestCore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(CoordinatorAiTestCore PUBLIC Qt6::Core)
    set_target_properties(CoordinatorAiTestCore PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

    add_executable(CoordinatorAiTurnPlanTests
        tests/coordinator_ai/turnplantests.cpp
    )
    target_include_directories(CoordinatorAiTurnPlanTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiTurnPlanTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiTurnPlanTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiTurnPlanTests
        COMMAND CoordinatorAiTurnPlanTests
    )
    cow_set_arena_test_path(CoordinatorAiTurnPlanTests)

    add_executable(CoordinatorAiBundleValuationTests
        tests/coordinator_ai/bundlevaluationtests.cpp
    )
    target_include_directories(CoordinatorAiBundleValuationTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiBundleValuationTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiBundleValuationTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiBundleValuationTests
        COMMAND CoordinatorAiBundleValuationTests
    )
    cow_set_arena_test_path(CoordinatorAiBundleValuationTests)

    add_executable(CoordinatorAiBundleBuilderTests
        tests/coordinator_ai/bundlebuildertests.cpp
    )
    target_include_directories(CoordinatorAiBundleBuilderTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiBundleBuilderTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiBundleBuilderTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiBundleBuilderTests
        COMMAND CoordinatorAiBundleBuilderTests
    )
    cow_set_arena_test_path(CoordinatorAiBundleBuilderTests)

    add_executable(CoordinatorAiReplyPassTests
        tests/coordinator_ai/replypasstests.cpp
        tests/coordinator_ai/propertystockdiagnosticfixture.h
        tests/coordinator_ai/unifiedteamvalue_shard01.cpp
        tests/coordinator_ai/unifiedteamvalue_shard02.cpp
        tests/coordinator_ai/unifiedteamvalue_shard03.cpp
        tests/coordinator_ai/unifiedteamvalue_shard04.cpp
        tests/coordinator_ai/unifiedteamvalue_shard05.cpp
        tests/coordinator_ai/unifiedteamvalue_shard06.cpp
        tests/coordinator_ai/unifiedteamvalue_shard07.cpp
        tests/coordinator_ai/unifiedteamvalue_shard08.cpp
        tests/coordinator_ai/unifiedteamvalue_shard09.cpp
        tests/coordinator_ai/v422regression_shard01.cpp
        tests/coordinator_ai/v422regression_shard02.cpp
        tests/coordinator_ai/v422regression_shard03.cpp
        tests/coordinator_ai/v422regression_shard04.cpp
        tests/coordinator_ai/v422regression_shard05.cpp
        tests/coordinator_ai/v422regression_shard06.cpp
        tests/coordinator_ai/v422regression_shard07.cpp
        tests/coordinator_ai/v422regression_shard08.cpp
        tests/coordinator_ai/v422regression_shard09.cpp
        tests/coordinator_ai/v422regression_shard10.cpp
        tests/coordinator_ai/v422regression_shard11.cpp
        tests/coordinator_ai/v422regression_shard12.cpp
    )
    target_compile_definitions(CoordinatorAiReplyPassTests PRIVATE COW_COORDINATED_REFINEMENT_TESTING)
    target_include_directories(CoordinatorAiReplyPassTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(CoordinatorAiReplyPassTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiReplyPassTests PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    add_test(NAME CoordinatorAiReplyPassTests COMMAND CoordinatorAiReplyPassTests)
    cow_set_arena_test_path(CoordinatorAiReplyPassTests)

    add_executable(CoordinatorAiPlanningTypesTests
        tests/coordinator_ai/planningtypestests.cpp
    )
    target_include_directories(CoordinatorAiPlanningTypesTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiPlanningTypesTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiPlanningTypesTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiPlanningTypesTests
        COMMAND CoordinatorAiPlanningTypesTests
    )
    cow_set_arena_test_path(CoordinatorAiPlanningTypesTests)

    add_executable(CoordinatorAiMobilityFieldTests
        tests/coordinator_ai/mobilityfieldtests.cpp
    )
    target_include_directories(CoordinatorAiMobilityFieldTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiMobilityFieldTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiMobilityFieldTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiMobilityFieldTests
        COMMAND CoordinatorAiMobilityFieldTests
    )
    cow_set_arena_test_path(CoordinatorAiMobilityFieldTests)

    add_executable(CoordinatorAiAttackOpportunityFieldTests
        tests/coordinator_ai/attackopportunityfieldtests.cpp
    )
    target_include_directories(CoordinatorAiAttackOpportunityFieldTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiAttackOpportunityFieldTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiAttackOpportunityFieldTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiAttackOpportunityFieldTests
        COMMAND CoordinatorAiAttackOpportunityFieldTests
    )
    cow_set_arena_test_path(CoordinatorAiAttackOpportunityFieldTests)

    add_executable(CoordinatorAiPropertyEconomicsTests
        tests/coordinator_ai/propertyeconomicstests.cpp
    )
    target_include_directories(CoordinatorAiPropertyEconomicsTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiPropertyEconomicsTests PRIVATE CoordinatorAiTestCore Qt6::Core)
    set_target_properties(CoordinatorAiPropertyEconomicsTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiPropertyEconomicsTests
        COMMAND CoordinatorAiPropertyEconomicsTests
    )
    cow_set_arena_test_path(CoordinatorAiPropertyEconomicsTests)

    add_executable(CoordinatorAiTypeIdentityTests
        tests/coordinator_ai/aitypeidentitytests.cpp
        game/GameEnums.h
        resource_management/gamemanager.h
    )
    target_include_directories(CoordinatorAiTypeIdentityTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiTypeIdentityTests PRIVATE ${QT_LIBRARIES})
    set_target_properties(CoordinatorAiTypeIdentityTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(NAME CoordinatorAiTypeIdentityTests COMMAND CoordinatorAiTypeIdentityTests)
    cow_set_arena_test_path(CoordinatorAiTypeIdentityTests)

    add_executable(CoordinatorAiTypeCodecTests
        tests/coordinator_ai/aitypecodectests.cpp
        game/GameEnums.h
        resource_management/gamemanager.h
    )
    target_include_directories(CoordinatorAiTypeCodecTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(CoordinatorAiTypeCodecTests PRIVATE ${QT_LIBRARIES})
    set_target_properties(CoordinatorAiTypeCodecTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(NAME CoordinatorAiTypeCodecTests COMMAND CoordinatorAiTypeCodecTests)
    cow_set_arena_test_path(CoordinatorAiTypeCodecTests)

    add_executable(CoordinatorAiGameVersionCompatibilityTests
        tests/coordinator_ai/gameversioncompatibilitytests.cpp
        coreengine/gameversion.cpp
        coreengine/gameversion.h
    )
    target_include_directories(CoordinatorAiGameVersionCompatibilityTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_compile_definitions(CoordinatorAiGameVersionCompatibilityTests PRIVATE
        COW_ANDROID_VERSION_NAME="${COW_ANDROID_VERSION_NAME}"
        COW_ANDROID_VERSION_CODE="${COW_ANDROID_VERSION_CODE}"
    )
    target_link_libraries(CoordinatorAiGameVersionCompatibilityTests PRIVATE Qt6::Core)
    set_target_properties(CoordinatorAiGameVersionCompatibilityTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME CoordinatorAiGameVersionCompatibilityTests
        COMMAND CoordinatorAiGameVersionCompatibilityTests
    )
    cow_set_arena_test_path(CoordinatorAiGameVersionCompatibilityTests)

    add_executable(GameWeaponRangeCheckTests
        tests/game/weaponrangechecktests.cpp
    )
    target_include_directories(GameWeaponRangeCheckTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(GameWeaponRangeCheckTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME GameWeaponRangeCheckTests
        COMMAND GameWeaponRangeCheckTests
    )
    cow_set_arena_test_path(GameWeaponRangeCheckTests)

    add_executable(GameActionSeedTests
        tests/game/gameactionseedtests.cpp
    )
    target_include_directories(GameActionSeedTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(GameActionSeedTests PRIVATE ${QT_LIBRARIES})
    set_target_properties(GameActionSeedTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME GameActionSeedTests
        COMMAND GameActionSeedTests
    )
    cow_set_arena_test_path(GameActionSeedTests)

    target_sources(${PROJECT_NAME} PRIVATE
        tests/arena/arenamatchconfig.cpp
        tests/arena/arenamatchconfig.h
        tests/arena/arenamatchrunner.cpp
        tests/arena/arenamatchrunner.h
        tests/arena/arenaactionprefix.cpp
        tests/arena/arenaactionprefix.h
        tests/arena/arenatestsupport.cpp
        tests/arena/arenatestsupport.h
        tests/arena/actionseedprobe.cpp
        tests/arena/actionseedprobe.h
        tests/arena/capturebonusprobe.cpp
        tests/arena/capturebonusprobe.h
        tests/arena/mobilityprobe.cpp
        tests/arena/mobilityprobe.h
        tests/arena/knowledgeprobe.cpp
        tests/arena/knowledgeprobe.h
        tests/arena/attackfactsprobe.cpp
        tests/arena/attackfactsprobe.h
        tests/arena/propertyfactsprobe.cpp
        tests/arena/propertyfactsprobe.h
        tests/arena/focusfireprobe.cpp
        tests/arena/focusfireprobe.h
        tests/arena/actionconstructionprobe.cpp
        tests/arena/actionconstructionprobe.h
        tests/arena/coordinatedintegrationprobe.cpp
        tests/arena/coordinatedintegrationprobe.h
        tests/coordinator_ai/damageoracletests.cpp
    )
    target_compile_definitions(${PROJECT_NAME} PRIVATE COW_ACTION_SEED_TESTING)
    set_property(SOURCE tests/arena/arenamatchrunner.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS COW_COORDINATED_REFINEMENT_TESTING
    )
    set_property(SOURCE coreengine/interpreter.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS COW_AI_ARENA_TESTING
    )
    set_property(SOURCE coreengine/workerObject.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS COW_AI_ARENA_TESTING
    )
    if (MINGW)
        set(ARENA_GGC_MIN_EXPAND 20)
        set(ARENA_GGC_MIN_HEAP_KB 32768)
        set_property(SOURCE
            ai/coreai.cpp
            ai/productionSystem/simpleproductionsystem.cpp
            APPEND PROPERTY COMPILE_OPTIONS
                -g1 "$<$<CXX_COMPILER_ID:GNU>:-fno-var-tracking;-fno-var-tracking-assignments;--param=ggc-min-expand=${ARENA_GGC_MIN_EXPAND};--param=ggc-min-heapsize=${ARENA_GGC_MIN_HEAP_KB}>"
        )
        target_link_options(${PROJECT_NAME} PRIVATE
            $<$<CONFIG:Debug>:-Wl,--no-keep-memory>
            $<$<CONFIG:Debug>:-Wl,--reduce-memory-overheads>
            $<$<CONFIG:Release>:-Wl,--strip-debug>
        )
    endif()

    add_executable(ArenaMatchConfigTests
        tests/arena/arenamatchconfigtests.cpp
        tests/arena/arenamatchconfig.cpp
        tests/arena/arenamatchconfig.h
    )
    target_include_directories(ArenaMatchConfigTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_compile_definitions(ArenaMatchConfigTests PRIVATE
        COW_ARENA_MATCH_CONFIG_STANDALONE
    )
    target_link_libraries(ArenaMatchConfigTests PRIVATE ${QT_LIBRARIES})
    set_target_properties(ArenaMatchConfigTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(NAME ArenaMatchConfigTests COMMAND ArenaMatchConfigTests)
    set_tests_properties(ArenaMatchConfigTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    cow_set_arena_test_path(ArenaMatchConfigTests)

    add_executable(ArenaMatchResultSchemaTests
        tests/arena/arenamatchresultschematests.cpp
    )
    target_link_libraries(
        ArenaMatchResultSchemaTests PRIVATE Qt6::Core
    )
    set_target_properties(ArenaMatchResultSchemaTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    set(ACTION_CONTROL_RESULT
        ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/action_control.json
    )
    configure_file(
        tests/arena/fixtures/action_control.json.in
        ${ACTION_CONTROL_RESULT}
        COPYONLY
    )
    add_test(
        NAME ArenaActionControlSchema
        COMMAND ${CMAKE_COMMAND}
            -DSCHEMA_EXE=$<TARGET_FILE:ArenaMatchResultSchemaTests>
            -DACTION_CONTROL_RESULT=${ACTION_CONTROL_RESULT}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/arena/actioncontrol.cmake
    )
    cow_set_arena_test_path(ArenaActionControlSchema)

    add_executable(CoordinatorAiAiChoiceTests
        tests/arena/arenamatchconfigtests.cpp
        tests/arena/arenamatchconfig.cpp
        tests/arena/arenamatchconfig.h
    )
    target_include_directories(CoordinatorAiAiChoiceTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_compile_definitions(CoordinatorAiAiChoiceTests PRIVATE
        COW_ARENA_MATCH_CONFIG_STANDALONE
    )
    target_link_libraries(CoordinatorAiAiChoiceTests PRIVATE ${QT_LIBRARIES})
    set_target_properties(CoordinatorAiAiChoiceTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(NAME CoordinatorAiAiChoiceTests COMMAND CoordinatorAiAiChoiceTests)
    set_tests_properties(CoordinatorAiAiChoiceTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    cow_set_arena_test_path(CoordinatorAiAiChoiceTests)

    add_executable(NormalAiInfluenceContestTests
        tests/normal_ai/influencecontesttests.cpp
    )
    target_include_directories(NormalAiInfluenceContestTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(NormalAiInfluenceContestTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME NormalAiInfluenceContestTests
        COMMAND NormalAiInfluenceContestTests
    )
    cow_set_arena_test_path(NormalAiInfluenceContestTests)

    add_executable(NormalAiUnloadSelectionTests
        tests/normal_ai/unloadselectiontests.cpp
    )
    target_include_directories(NormalAiUnloadSelectionTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(NormalAiUnloadSelectionTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME NormalAiUnloadSelectionTests
        COMMAND NormalAiUnloadSelectionTests
    )
    cow_set_arena_test_path(NormalAiUnloadSelectionTests)

    add_executable(NormalAiFastBattleEstimateTests
        tests/normal_ai/fastbattleestimatetests.cpp
    )
    target_include_directories(NormalAiFastBattleEstimateTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(NormalAiFastBattleEstimateTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME NormalAiFastBattleEstimateTests
        COMMAND NormalAiFastBattleEstimateTests
    )
    cow_set_arena_test_path(NormalAiFastBattleEstimateTests)

    add_executable(NormalAiBuildingThreatTests
        tests/normal_ai/buildingthreattests.cpp
    )
    target_include_directories(NormalAiBuildingThreatTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(NormalAiBuildingThreatTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME NormalAiBuildingThreatTests
        COMMAND NormalAiBuildingThreatTests
    )
    cow_set_arena_test_path(NormalAiBuildingThreatTests)

    add_executable(NormalAiFarAwayCaptureReservationTests
        tests/normal_ai/farawaycapturereservationtests.cpp
    )
    target_include_directories(NormalAiFarAwayCaptureReservationTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(NormalAiFarAwayCaptureReservationTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME NormalAiFarAwayCaptureReservationTests
        COMMAND NormalAiFarAwayCaptureReservationTests
    )
    cow_set_arena_test_path(NormalAiFarAwayCaptureReservationTests)

    add_executable(NormalAiCounterDamageMemoTests
        tests/normal_ai/counterdamagememotests.cpp
    )
    target_include_directories(NormalAiCounterDamageMemoTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_target_properties(NormalAiCounterDamageMemoTests PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
    )
    add_test(
        NAME NormalAiCounterDamageMemoTests
        COMMAND NormalAiCounterDamageMemoTests
    )
    cow_set_arena_test_path(NormalAiCounterDamageMemoTests)

    set(ARENA_SMOKE_RUN_DIR ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/smoke)
    file(MAKE_DIRECTORY ${ARENA_SMOKE_RUN_DIR})
    configure_file(
        tests/arena/fixtures/smoke_init.js
        ${ARENA_SMOKE_RUN_DIR}/init.js
        COPYONLY
    )
    add_test(
        NAME ArenaSupportSmoke
        COMMAND ${CMAKE_COMMAND} -E env
            "COW_AI_ARENA_TEST=1"
            $<TARGET_FILE:${PROJECT_NAME}>
            --noUi
            --noAudio
            --spawnAiProcess 0
            --mods=
            --userPath ${ARENA_SMOKE_RUN_DIR}/
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(ArenaSupportSmoke PROPERTIES TIMEOUT 120)
    cow_set_arena_test_path(ArenaSupportSmoke)

    set(ARENA_CAPTURE_BONUS_RUN_DIR
        ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/capture_bonus
    )
    file(MAKE_DIRECTORY ${ARENA_CAPTURE_BONUS_RUN_DIR})
    configure_file(
        tests/arena/fixtures/capture_bonus_init.js
        ${ARENA_CAPTURE_BONUS_RUN_DIR}/init.js
        COPYONLY
    )
    add_test(
        NAME ArenaCaptureBonusPurity
        COMMAND ${CMAKE_COMMAND} -E env
            "COW_AI_ARENA_TEST=1"
            $<TARGET_FILE:${PROJECT_NAME}>
            --noUi
            --noAudio
            --spawnAiProcess 0
            --mods=
            --userPath ${ARENA_CAPTURE_BONUS_RUN_DIR}/
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(ArenaCaptureBonusPurity PROPERTIES TIMEOUT 120)
    cow_set_arena_test_path(ArenaCaptureBonusPurity)

    set(ARENA_ACTION_SEED_RUN_DIR
        ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/action_seed
    )
    file(MAKE_DIRECTORY ${ARENA_ACTION_SEED_RUN_DIR})
    configure_file(
        tests/arena/fixtures/action_seed_init.js
        ${ARENA_ACTION_SEED_RUN_DIR}/init.js
        COPYONLY
    )
    add_test(
        NAME ArenaActionSeedDeterminism
        COMMAND ${CMAKE_COMMAND} -E env
            "COW_AI_ARENA_TEST=1"
            $<TARGET_FILE:${PROJECT_NAME}>
            --noUi
            --noAudio
            --spawnAiProcess 0
            --mods=
            --userPath ${ARENA_ACTION_SEED_RUN_DIR}/
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(ArenaActionSeedDeterminism PROPERTIES TIMEOUT 120)
    cow_set_arena_test_path(ArenaActionSeedDeterminism)

    set(ARENA_ACTION_FIRE_RUN_DIR
        ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/action_fire_taken_damage
    )
    file(MAKE_DIRECTORY ${ARENA_ACTION_FIRE_RUN_DIR})
    configure_file(
        tests/arena/fixtures/action_fire_taken_damage_init.js
        ${ARENA_ACTION_FIRE_RUN_DIR}/init.js
        COPYONLY
    )
    add_test(
        NAME ArenaActionFireTakenDamageForwarding
        COMMAND ${CMAKE_COMMAND} -E env
            "COW_AI_ARENA_TEST=1"
            $<TARGET_FILE:${PROJECT_NAME}>
            --noUi
            --noAudio
            --spawnAiProcess 0
            --mods=
            --userPath ${ARENA_ACTION_FIRE_RUN_DIR}/
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(ArenaActionFireTakenDamageForwarding PROPERTIES TIMEOUT 120)
    cow_set_arena_test_path(ArenaActionFireTakenDamageForwarding)

    set(ARENA_MOBILITY_RUN_DIR
        ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/mobility
    )
    file(MAKE_DIRECTORY ${ARENA_MOBILITY_RUN_DIR})
    configure_file(
        tests/arena/fixtures/mobility_init.js
        ${ARENA_MOBILITY_RUN_DIR}/init.js
        COPYONLY
    )
    add_test(
        NAME ArenaMobilityFieldDifferential
        COMMAND ${CMAKE_COMMAND} -E env
            "COW_AI_ARENA_TEST=1"
            $<TARGET_FILE:${PROJECT_NAME}>
            --noUi
            --noAudio
            --spawnAiProcess 0
            --mods=
            --userPath ${ARENA_MOBILITY_RUN_DIR}/
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(ArenaMobilityFieldDifferential PROPERTIES TIMEOUT 300)
    cow_set_arena_test_path(ArenaMobilityFieldDifferential)

    function(cow_add_arena_probe_test testName fixturePath timeoutSeconds)
        set(runDir ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/${testName})
        file(MAKE_DIRECTORY ${runDir})
        configure_file(${fixturePath} ${runDir}/init.js COPYONLY)
        add_test(
            NAME ${testName}
            COMMAND ${CMAKE_COMMAND} -E env "COW_AI_ARENA_TEST=1"
                $<TARGET_FILE:${PROJECT_NAME}> --noUi --noAudio
                --spawnAiProcess 0 --mods= --userPath ${runDir}/
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )
        set_tests_properties(${testName} PROPERTIES TIMEOUT ${timeoutSeconds})
        cow_set_arena_test_path(${testName})
    endfunction()
    cow_add_arena_probe_test(
        ArenaKnowledgeFacts tests/arena/fixtures/knowledge_init.js 120)
    cow_add_arena_probe_test(
        ArenaAttackOpportunityDifferential tests/arena/fixtures/attack_init.js 300)
    cow_add_arena_probe_test(
        ArenaPropertyEconomics tests/arena/fixtures/property_init.js 120)
    cow_add_arena_probe_test(
        ArenaFocusFireExposure tests/arena/fixtures/focus_fire_init.js 300)
    cow_add_arena_probe_test(
        ArenaCoordinatedActionConstruction tests/arena/fixtures/action_construction_init.js 120)
    cow_add_arena_probe_test(
        ArenaCoordinatedIntegration tests/arena/fixtures/coordinated_integration_init.js 300)
    cow_add_arena_probe_test(
        ArenaCoordinatedPauseGate tests/arena/fixtures/pause_gate_init.js 300)
    cow_add_arena_probe_test(
        ArenaCoordinatedFirstFailureReplan tests/arena/fixtures/failure_replan_init.js 300)
    cow_add_arena_probe_test(
        ArenaCoordinatedSecondFailureFallback tests/arena/fixtures/failure_fallback_init.js 300)

    function(cow_add_coordinated_shell_test testName operationName)
        set(runDir ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/${testName})
        file(MAKE_DIRECTORY ${runDir})
        set(ARENA_COORDINATED_SHELL_OPERATION ${operationName})
        configure_file(
            tests/arena/fixtures/coordinated_shell_init.js
            ${runDir}/init.js
            @ONLY
        )
        add_test(
            NAME ${testName}
            COMMAND ${CMAKE_COMMAND} -E env
                "COW_AI_ARENA_TEST=1"
                $<TARGET_FILE:${PROJECT_NAME}>
                --noUi
                --noAudio
                --spawnAiProcess 0
                --mods=
                --userPath ${runDir}/
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )
        set_tests_properties(${testName} PROPERTIES TIMEOUT 120)
        cow_set_arena_test_path(${testName})
    endfunction()
    cow_add_coordinated_shell_test(ArenaCoordinatedShell coordinatedShell)
    cow_add_coordinated_shell_test(
        ArenaCoordinatedShellPauseFallback
        coordinatedShellPauseFallback
    )
    add_custom_target(CoordinatorAiDamageOracleTests DEPENDS ${PROJECT_NAME})
    cow_add_coordinated_shell_test(
        CoordinatorAiDamageOracleTests
        damageOracle
    )

    set(ARENA_AI_CHOICE_RUN_DIR
        ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/ai_choice
    )
    file(MAKE_DIRECTORY ${ARENA_AI_CHOICE_RUN_DIR})
    configure_file(
        tests/arena/fixtures/ai_choice_init.js
        ${ARENA_AI_CHOICE_RUN_DIR}/init.js
        COPYONLY
    )
    add_test(
        NAME ArenaAiChoice
        COMMAND ${CMAKE_COMMAND} -E env
            "COW_AI_ARENA_TEST=1"
            $<TARGET_FILE:${PROJECT_NAME}>
            --noUi
            --noAudio
            --spawnAiProcess 0
            --mods=
            --userPath ${ARENA_AI_CHOICE_RUN_DIR}/
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
    set_tests_properties(ArenaAiChoice PROPERTIES TIMEOUT 120)
    cow_set_arena_test_path(ArenaAiChoice)

    set(ARENA_MATCH_MAP_PATH "maps/2_player/Bean Island.map")
    set(ARENA_MATCH_AI_TYPE_0 "Normal")
    set(ARENA_MATCH_AI_TYPE_1 "Normal")
    set(ARENA_MATCH_CO_0 "CO_ANDY")
    set(ARENA_MATCH_CO_1 "CO_JESS")
    set(ARENA_MATCH_MASTER_SEED 20260828)
    set(ARENA_MATCH_WATCHDOG_MS 180000)
    set(ARENA_MATCH_RESULT_FILE_NAME "arena_match_result.json")
    function(cow_add_configured_match_test testName turnLimit stopDay stopPlayer)
        set(runDir ${CMAKE_CURRENT_BINARY_DIR}/tests/arena/${testName})
        file(MAKE_DIRECTORY ${runDir})
        set(ARENA_MATCH_TURN_LIMIT ${turnLimit})
        set(ARENA_MATCH_STOP_DAY ${stopDay})
        set(ARENA_MATCH_STOP_PLAYER ${stopPlayer})
        configure_file(
            tests/arena/fixtures/arena_match.json.in
            ${runDir}/arena_match.json
            @ONLY
        )
        add_test(
            NAME ${testName}
            COMMAND ${CMAKE_COMMAND}
                -DARENA_EXE=$<TARGET_FILE:${PROJECT_NAME}>
                -DARENA_WORKING_DIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}
                -DARENA_RUN_DIR=${runDir}
                -DARENA_RESULT_FILE_NAME=${ARENA_MATCH_RESULT_FILE_NAME}
                -DARENA_EXPECTED_STOP_DAY=${stopDay}
                -DARENA_EXPECTED_STOP_PLAYER=${stopPlayer}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/arena/arenarun.cmake
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )
        set_tests_properties(${testName} PROPERTIES TIMEOUT 240)
        cow_set_arena_test_path(${testName})
    endfunction()
    cow_add_configured_match_test(ArenaConfiguredMatchSmoke 1 null null)
    cow_add_configured_match_test(ArenaConfiguredMatchStopBoundary 3 1 0)
    # Developer-only tests that are kept out of the repository register themselves here.
    include(tests/localtests.cmake OPTIONAL)
endif()


if (BUILD_TESTING)
    target_sources(${PROJECT_NAME} PRIVATE
        tests/counterpoint_ai/counterpointtestsupport.cpp
        tests/counterpoint_ai/counterpointtestsupport.h
    )
    target_compile_definitions(${PROJECT_NAME} PRIVATE COW_COUNTERPOINT_TESTING)
    if (MINGW)
        set(COUNTERPOINT_GGC_MIN_EXPAND 20)
        set(COUNTERPOINT_GGC_MIN_HEAP_KB 32768)
        set_property(SOURCE
            ai/coordinator/combatmilestone.cpp
            ai/coreai.cpp
            ai/productionSystem/simpleproductionsystem.cpp
            APPEND PROPERTY COMPILE_OPTIONS
                -g1 "$<$<CXX_COMPILER_ID:GNU>:-fno-var-tracking;-fno-var-tracking-assignments;--param=ggc-min-expand=${COUNTERPOINT_GGC_MIN_EXPAND};--param=ggc-min-heapsize=${COUNTERPOINT_GGC_MIN_HEAP_KB}>"
        )
        target_link_options(${PROJECT_NAME} PRIVATE
            $<$<CONFIG:Debug>:-Wl,--no-keep-memory>
            $<$<CONFIG:Debug>:-Wl,--reduce-memory-overheads>
            $<$<CONFIG:Release>:-Wl,--strip-debug>
        )
    endif()
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
        NAME CounterpointCharacterization
        COMMAND ${CMAKE_COMMAND} -E env
            "COMMANDER_WARS_EXE=$<TARGET_FILE:${PROJECT_NAME}>"
            "COMMANDER_WARS_QT_BIN=${_qt_bin_dir}"
            "COMMANDER_WARS_OPENSSL_BIN=${OPENSSL_ROOT_DIR}/bin"
            ${Python3_EXECUTABLE} -m pytest -q -p no:cacheprovider
            --basetemp ${CMAKE_CURRENT_BINARY_DIR}/counterpoint-pytest-temp
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/counterpoint_ai/test_characterization.py
    )
endif()

if (PRECOMPILED_HEADERS)
    cow_setup_precompiled_headers(${PROJECT_NAME})
endif()

if (SCRIPTSOURCESUPPORT AND PRECOMPILED_HEADERS)
    # The QV4 private headers compile without the shared precompiled header.
    set_source_files_properties(coreengine/scriptfunctionsource.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()

set_target_properties(${PROJECT_NAME} PROPERTIES
    WIN32_EXECUTABLE TRUE
    MACOSX_BUNDLE TRUE
    )

set_target_properties(${PROJECT_NAME} PROPERTIES
    QT_ANDROID_PACKAGE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android"
    )

set_target_properties(${PROJECT_NAME} PROPERTIES
    QT_ANDROID_VERSION_NAME ${COW_ANDROID_VERSION_NAME}
    )

set_target_properties(${PROJECT_NAME} PROPERTIES
    QT_ANDROID_VERSION_CODE ${COW_ANDROID_VERSION_CODE}
    )

if ("${CMAKE_SYSTEM_NAME}" STREQUAL "Windows")
    target_link_libraries(${PROJECT_NAME} PUBLIC
        ${QT_LIBRARIES}
        # special linking of libs for windows
        Dbghelp
        Xinput
        )
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
    target_link_libraries(${PROJECT_NAME} PUBLIC
        ${QT_LIBRARIES}
        )
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Darwin")
    target_link_libraries(${PROJECT_NAME} PUBLIC
        ${QT_LIBRARIES}
        "-framework IOKit"
        )
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Linux")
    target_link_libraries(${PROJECT_NAME} PUBLIC
        ${QT_LIBRARIES}
        )
endif()

if(PRECOMPILEDOPENSSL AND "${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
    # bundles libssl_3.so/libcrypto_3.so into the APK so Qt's TLS backend can dlopen them
    add_android_openssl_libraries(${PROJECT_NAME})
endif()

qt_finalize_target(${PROJECT_NAME})

##############################################################
# Translation section                                        #
##############################################################
if(NOT "${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
    # translation target isn't supported by qt 6 for android right now
    # create translation here :)
    set(LUPDATE_OPTIONS "-I ${CMAKE_CURRENT_SOURCE_DIR}")
    message ("Language Update Options: ${LUPDATE_OPTIONS}")
    # created translation files
    set(TS_FILES
        translation/lang_de_DE.ts
        translation/lang_en.ts
        translation/lang_zh-tw.ts
        )
    # adds the translations and a target for it

    FILE(GLOB_RECURSE scripts RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "resources/*.js")
    FILE(GLOB_RECURSE uiXmls RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "resources/ui/*.xml")
    qt_create_translation(
        QM_FILES
        ${${PROJECT_NAME}_SRCS}
        ${scripts}
        ${uiXmls}
        ${TS_FILES}
        OPTIONS "${LUPDATE_OPTIONS}")
    qt_add_translation(${PROJECT_NAME}_QM_FILES ${TS_FILES})
    add_custom_target(${PROJECT_NAME}_translations DEPENDS ${QM_FILES})
endif()

##############################################################
# end of this is just for the ide view nothing for execution #
##############################################################

##############################################################
# Install section                                            #
##############################################################
# get qt dir
get_target_property(_qmake_executable Qt6::qmake IMPORTED_LOCATION)
get_filename_component(QT_BIN_DIR "${_qmake_executable}" DIRECTORY)
message("Qt-Bin-Dir: " ${QT_BIN_DIR})

# those libs are not the same for each platform and need to be selected based on the os
if ("${CMAKE_SYSTEM_NAME}" STREQUAL "Windows")
    set(LibNameStart "Qt6")
    set(LibNameEnd ".dll")
    if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug" AND "${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
        set(LibNameEnd "d.dll")
    endif()
    set(${PROJECT_NAME}_INSTALL_OS_LIBS
        ${QT_BIN_DIR}/libstdc++-6.dll
        ${QT_BIN_DIR}/libwinpthread-1.dll
        ${QT_BIN_DIR}/libgcc_s_seh-1.dll
        ${OPENSSL_INCLUDE_DIR}/../bin/libcrypto-1_1-x64.dll
        ${OPENSSL_INCLUDE_DIR}/../bin/libcrypto-1_1.dll
        ${ADDR_2_LINE}
    )
    set(${PROJECT_NAME}_INSTALL_QT_PLATFORMS_LIBS
        ${QT_BIN_DIR}/../plugins/platforms/qwindows${LibNameEnd}
    )
    set(${PROJECT_NAME}_INSTALL_QT_SQL_LIBS
        ${QT_BIN_DIR}/../plugins/sqldrivers/qsqlite${LibNameEnd}
    )
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Darwin")
    set(LibNameStart "../lib/libQt6")
    set(LibNameEnd ".so")
    set(${PROJECT_NAME}_INSTALL_OS_LIBS
    )
    set(${PROJECT_NAME}_INSTALL_QT_PLATFORMS_LIBS
    )

elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Linux")
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
else()
    message(FATAL_ERROR "Unsupported OS found")
endif()

message("using qt lib naming convention: ${LibNameStart}Libname${LibNameEnd}")

set(${PROJECT_NAME}_INSTALL_QT_LIBS
    ${QT_BIN_DIR}/${LibNameStart}Qml${LibNameEnd}
    ${QT_BIN_DIR}/${LibNameStart}Core${LibNameEnd}
    ${QT_BIN_DIR}/${LibNameStart}Network${LibNameEnd}
    ${QT_BIN_DIR}/${LibNameStart}Gui${LibNameEnd}
    ${QT_BIN_DIR}/${LibNameStart}Widgets${LibNameEnd}
    ${QT_BIN_DIR}/${LibNameStart}Xml${LibNameEnd}
    ${QT_BIN_DIR}/${LibNameStart}Sql${LibNameEnd}
)

if (GRAPHICSUPPORT)
    set(${PROJECT_NAME}_INSTALL_QT_LIBS
        ${${PROJECT_NAME}_INSTALL_QT_LIBS}
        ${QT_BIN_DIR}/${LibNameStart}OpenGL${LibNameEnd}
    )
endif()

message("install lib dir: ${CMAKE_INSTALL_PREFIX}")
# install folders and executable

if("${CMAKE_SYSTEM_NAME}" STREQUAL "Windows")
    install(TARGETS ${PROJECT_NAME}
        RUNTIME         DESTINATION         "."
        BUNDLE          DESTINATION         "."
        LIBRARY         DESTINATION         "."
    )

    install(DIRECTORY templates DESTINATION "/")
    if (DEPLOY_RESOURCES_AS_FOLDER)
        message("Installing resources as folder")
        install(DIRECTORY resources DESTINATION             "/")
        install(DIRECTORY maps DESTINATION                  "/")
        install(FILES ${QM_FILES} DESTINATION               "resources/translation/" OPTIONAL)
        install(DIRECTORY customTerrainImages DESTINATION   "/")
        install(DIRECTORY mods DESTINATION                  "/")
        install(DIRECTORY savegames DESTINATION             "/")
        install(DIRECTORY data DESTINATION                  "/")
    endif()
    # install libs
    install(FILES ${${PROJECT_NAME}_INSTALL_QT_LIBS}            DESTINATION     "/"             OPTIONAL)
    install(FILES ${${PROJECT_NAME}_INSTALL_OS_LIBS}            DESTINATION     "/"             OPTIONAL)
    install(FILES ${${PROJECT_NAME}_INSTALL_QT_PLATFORMS_LIBS}  DESTINATION     "platforms"     OPTIONAL)
    install(FILES ${${PROJECT_NAME}_INSTALL_QT_SQL_LIBS}        DESTINATION     "sqldrivers"    OPTIONAL)
    install(FILES xinput1_3.dll                                 DESTINATION     "/"             OPTIONAL)
    install(FILES ${OPENSSL_LIBS}                               DESTINATION     "/"             OPTIONAL)

elseif ("${CMAKE_SYSTEM_NAME}" STREQUAL "Linux")
    string(TOLOWER ${PROJECT_NAME} PROJECT_NAME_LOWER)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        OUTPUT_NAME "${PROJECT_NAME_LOWER}"
    )
    install(TARGETS ${PROJECT_NAME}
        RUNTIME         DESTINATION         "bin"
        BUNDLE          DESTINATION         "bin"
        LIBRARY         DESTINATION         "bin"
    )

    if (DEPLOY_RESOURCES_AS_FOLDER)
        message("Installing resources as folder")
        install(DIRECTORY resources DESTINATION             "share/commander_wars")
        install(DIRECTORY maps DESTINATION                  "share/commander_wars")
        install(DIRECTORY customTerrainImages DESTINATION   "share/commander_wars")
        install(DIRECTORY mods DESTINATION                  "share/commander_wars")
        install(DIRECTORY savegames DESTINATION             "share/commander_wars")
        install(DIRECTORY data DESTINATION                  "share/commander_wars")
    endif()
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
    if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/android-build/build/outputs/apk/debug/android-build-debug.apk"
                DESTINATION "."                   RENAME "${PROJECT_NAME}_${ANDROID_ABI}.apk" OPTIONAL)
    else("Release")
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/android-build/build/outputs/apk/release/android-build-release-signed.apk"
                DESTINATION "."                   RENAME "${PROJECT_NAME}_${ANDROID_ABI}.apk" OPTIONAL)
    endif()
else()
    install(TARGETS ${PROJECT_NAME}
        RUNTIME         DESTINATION         "."
        BUNDLE          DESTINATION         "."
        LIBRARY         DESTINATION         ".")
endif()

if("${CMAKE_SYSTEM_NAME}" STREQUAL "Windows")
    set(FullInstallPath "${CMAKE_INSTALL_PREFIX}/${INSTALL_PATH}/")
    message("Build will run windeployqt ${_qt_bin_dir} ${WINDEPLOYQT_EXECUTABLE} with path ${FullInstallPath}")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E
        env PATH="${_qt_bin_dir}" "${WINDEPLOYQT_EXECUTABLE}"
                "$<TARGET_FILE:${PROJECT_NAME}>"
                --libdir \"${FullInstallPath}\"
                --plugindir \"${FullInstallPath}\"
                --compiler-runtime
                --no-quick-import
                --no-translations
        COMMENT "Running windeployqt..."
    )
    # create pdb information
    add_custom_target(createPdb
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/cv2pdb/cv2pdb.exe ${CMAKE_INSTALL_PREFIX}/Commander_Wars.exe
        COMMENT "Running cv2pdb.exe..."
    )
elseif("${CMAKE_SYSTEM_NAME}" STREQUAL "Darwin")
    message("Build will run macdeployqt ${MACDEPLOYQT_EXECUTABLE}")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND "${MACDEPLOYQT_EXECUTABLE}"
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>/../.."
            -always-overwrite
        COMMENT "Running macdeployqt..."
    )
    # Re-sign the bundle (ad-hoc) after macdeployqt/manual plugin copies modified its contents.
    # `codesign --deep` signs bundles outside-in and mishandles versioned framework bundles
    # (Contents/Frameworks/Qt*.framework/Versions/A + "Current" symlink), which can leave nested
    # frameworks/plugins with an invalid/stale signature even though the outer .app signature
    # itself still verifies fine. Launching the raw executable directly only checks its own
    # signature, so it "works", while LaunchServices (double-clicking the .app in Finder) performs
    # a full recursive validation, finds the broken nested signatures and the app hangs/never
    # finishes launching. Sign every nested framework/plugin individually first (inside-out),
    # then sign the outer bundle without --deep. Also strip any leftover xattrs (e.g. quarantine
    # flags reintroduced by zipping) that can make codesign/Gatekeeper re-flag nested binaries.
    # Use "-exec ... +" (batches args, no trailing ";") instead of "-exec ... \;" since the
    # semicolon needs multiple layers of escaping (CMake, make, shell) that's easy to break.
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND /usr/bin/xattr -cr "$<TARGET_FILE_DIR:${PROJECT_NAME}>/../.."
        COMMAND /bin/sh -c "find '$<TARGET_FILE_DIR:${PROJECT_NAME}>/../../Contents/Frameworks' -name '*.framework' -exec codesign --force --sign - {} +"
        COMMAND /bin/sh -c "find '$<TARGET_FILE_DIR:${PROJECT_NAME}>/../../Contents/PlugIns' -name '*.dylib' -exec codesign --force --sign - {} +"
        COMMAND /bin/sh -c "find '$<TARGET_FILE_DIR:${PROJECT_NAME}>/../../Contents/Frameworks' -name '*.dylib' -exec codesign --force --sign - {} +"
        COMMAND codesign --force --sign - "$<TARGET_FILE_DIR:${PROJECT_NAME}>/../.."
        COMMENT "Ad-hoc codesigning app bundle (inside-out)..."
    )
endif()

if ("${CMAKE_BUILD_TYPE}" STREQUAL "Release")
    message("Build will zip artifacts")
    add_custom_target(createReleaseZip
        WORKING_DIRECTORY "${CMAKE_INSTALL_PREFIX}/../"
        COMMAND ${CMAKE_COMMAND} -E tar
        "cfv"
        "${CMAKE_INSTALL_PREFIX}/../Commander_Wars.zip"
        --format=zip
        "${CMAKE_INSTALL_PREFIX}/"
        COMMENT "Zipping Commander Wars..."
    )
endif()
