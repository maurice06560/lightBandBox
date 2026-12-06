cmake_minimum_required(VERSION 3.22)

project(MBoxCore VERSION 0.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(MBOX_BUILD_TESTS "Build the MBoxCoreTests unit test runner" ON)
option(MBOX_BUILD_RACK "Build the headless Rack application (links the MBoxCore shared library)" ON)
option(MBOX_BUILD_UI "Build the OneBoxBand JUCE UI application (compiles the library in)" ON)
set(MBOX_ASIO_SDK_DIR "" CACHE PATH "Windows only: the Steinberg ASIO SDK folder (the one containing common/iasiodrv.h)")
set(MBOX_SANITIZE "" CACHE STRING "Builds the test runner with a sanitizer: empty (none), address, thread or realtime (Clang 20+)")
set_property(CACHE MBOX_SANITIZE PROPERTY STRINGS "" address thread realtime)

#===============================================================================
# Sanitizers (MBOX_SANITIZE), for the test runner and everything compiled into it (not the
# prebuilt SQLite static library, which MBoxCore shares). Use a
# separate build directory per sanitizer. realtime is Clang's RealtimeSanitizer: it reports
# allocations, locks and system calls inside functions marked MBOX_NONBLOCKING
# (Sources/MBoxRealtime.h); Apple Clang doesn't have it (use Homebrew's LLVM, for example).
#===============================================================================
set(MBOX_SANITIZE_FLAGS "")

if(MBOX_SANITIZE)
    if(NOT MBOX_SANITIZE MATCHES "^(address|thread|realtime)$")
        message(FATAL_ERROR "MBOX_SANITIZE must be empty, address, thread or realtime (not '${MBOX_SANITIZE}')")
    endif()

    include(CheckCXXCompilerFlag)
    set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=${MBOX_SANITIZE}")
    check_cxx_compiler_flag("-fsanitize=${MBOX_SANITIZE}" MBOX_HAS_SANITIZER_${MBOX_SANITIZE})
    unset(CMAKE_REQUIRED_LINK_OPTIONS)

    if(NOT MBOX_HAS_SANITIZER_${MBOX_SANITIZE})
        message(FATAL_ERROR "The compiler (${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}) doesn't support "
                            "-fsanitize=${MBOX_SANITIZE}. The realtime sanitizer needs Clang 20 or later, which Apple "
                            "Clang isn't: configure with -DCMAKE_CXX_COMPILER=<LLVM clang++> (and CMAKE_C_COMPILER).")
    endif()

    set(MBOX_SANITIZE_FLAGS -fsanitize=${MBOX_SANITIZE} -fno-omit-frame-pointer -g)
endif()

add_subdirectory(JUCE)

#===============================================================================
# SQLite (ThirdParty/sqlite, the amalgamation): the analysis database. A static library
# with hidden symbols, linked by MBoxCoreSources. One connection per thread, foreign keys on,
# no extension loading. Third-party code: its warnings are silenced.
#===============================================================================
add_library(MBoxSqlite3 STATIC ThirdParty/sqlite/sqlite3.c)
target_compile_definitions(MBoxSqlite3
    PRIVATE
        SQLITE_THREADSAFE=2
        SQLITE_DEFAULT_FOREIGN_KEYS=1
        SQLITE_OMIT_LOAD_EXTENSION=1
        SQLITE_DQS=0
        SQLITE_DEFAULT_WAL_SYNCHRONOUS=1)
target_compile_options(MBoxSqlite3 PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
set_target_properties(MBoxSqlite3 PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden)

#===============================================================================
# MBoxCoreSources: the library's sources, JUCE modules and settings, as an INTERFACE
# target. Whatever links it compiles all of it, so a binary only ever contains one
# copy of JUCE:
#   - MBoxCore (shared) compiles it for the headless rack app, with JUCE hidden inside.
#   - MBoxCoreEmbedded compiles it into a JUCE UI app or the tests, next to the app's
#     own JUCE modules.
#===============================================================================
add_library(MBoxCoreSources INTERFACE)

target_sources(MBoxCoreSources
    INTERFACE
        Sources/MBoxCoreAudio.cpp
        Sources/Analysis/MBoxAnalysisAccumulator.cpp
        Sources/Analysis/MBoxAnalysisAlgorithms.cpp
        Sources/Analysis/MBoxAnalysisBuiltInProfiles.cpp
        Sources/Analysis/MBoxAnalysisCapture.cpp
        Sources/Analysis/MBoxAnalysisJson.cpp
        Sources/Analysis/MBoxAnalysisSession.cpp
        Sources/Analysis/MBoxAnalysisTypes.cpp
        Sources/Analysis/MBoxAnalyzer.cpp
        Sources/Audio/MBoxAudioClipCache.cpp
        Sources/Audio/MBoxAudioEngine.cpp
        Sources/Audio/MBoxClickSynth.cpp
        Sources/Audio/MBoxDmxSender.cpp
        Sources/Audio/MBoxLivePool.cpp
        Sources/Audio/MBoxLoopbackProbe.cpp
        Sources/Audio/MBoxMidiSender.cpp
        Sources/Audio/MBoxPreRenderer.cpp
        Sources/Audio/MBoxRenderer.cpp
        Sources/Audio/MBoxSongPlayer.cpp
        Sources/Audio/MBoxTuner.cpp
        Sources/Model/MBoxBank.cpp
        Sources/Model/MBoxPlaylist.cpp
        Sources/Model/MBoxRig.cpp
        Sources/Model/MBoxSong.cpp
        Sources/Model/MBoxTimeline.cpp
        Sources/Model/MBoxTrack.cpp
        Sources/Model/MBoxTypes.cpp
        Sources/Persistence/MBoxAnalysisDatabase.cpp
        Sources/Persistence/MBoxSqlite.cpp
        Sources/Persistence/MBoxStorage.cpp
        Sources/Plugins/MBoxEffectChain.cpp
        Sources/Plugins/MBoxLiveInput.cpp
        Sources/Plugins/MBoxPluginHost.cpp
        Sources/Plugins/MBoxPluginScanner.cpp
        Sources/TCPServer/MBoxServer.cpp)

target_include_directories(MBoxCoreSources
    INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/Sources"
        "${CMAKE_CURRENT_BINARY_DIR}")

target_compile_definitions(MBoxCoreSources
    INTERFACE
        MBOX_VERSION_STRING="${PROJECT_VERSION}"
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_PLUGINHOST_VST3=1     # bank-slot chains, inserts and master chains host VST3s
        $<$<PLATFORM_ID:Darwin>:JUCE_PLUGINHOST_AU=1>)

target_link_libraries(MBoxCoreSources
    INTERFACE
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_processors
        juce::juce_dsp             # analysis: FFT, oversampling
        MBoxSqlite3
        # AU hosting needs CoreAudioKit, which JUCE only adds for its own app/plugin targets
        "$<$<PLATFORM_ID:Darwin>:-framework CoreAudioKit>")

# Low-latency audio on Windows needs ASIO. The SDK can't be redistributed, so it isn't in the repository.
if(WIN32 AND MBOX_ASIO_SDK_DIR)
    target_compile_definitions(MBoxCoreSources INTERFACE JUCE_ASIO=1)
    target_include_directories(MBoxCoreSources INTERFACE "${MBOX_ASIO_SDK_DIR}/common")
elseif(WIN32)
    message(WARNING "MBOX_ASIO_SDK_DIR is not set: building without ASIO, so only WASAPI/DirectSound latencies are available")
endif()

#===============================================================================
# MBoxCore: the shared library for the headless rack app
#===============================================================================
add_library(MBoxCore SHARED)

target_link_libraries(MBoxCore
    PRIVATE
        MBoxCoreSources
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

target_compile_definitions(MBoxCore PRIVATE JUCE_STANDALONE_APPLICATION=0)

target_include_directories(MBoxCore
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/Sources"
        "${CMAKE_CURRENT_BINARY_DIR}")

# Only symbols marked MBOX_EXPORT (the public API) are exported, not the whole of JUCE
include(GenerateExportHeader)
generate_export_header(MBoxCore BASE_NAME MBOX EXPORT_FILE_NAME mbox_export.h)

set_target_properties(MBoxCore PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    OBJC_VISIBILITY_PRESET hidden
    OBJCXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR})

#===============================================================================
# MBoxCoreEmbedded: for a JUCE app that compiles the library into itself (the UI app)
# and for the tests. MBOX_STATIC_DEFINE turns MBOX_EXPORT into nothing.
#===============================================================================
add_library(MBoxCoreEmbedded INTERFACE)
target_link_libraries(MBoxCoreEmbedded INTERFACE MBoxCoreSources)
target_compile_definitions(MBoxCoreEmbedded INTERFACE MBOX_STATIC_DEFINE)

#===============================================================================
# Tests
#===============================================================================
if(MBOX_BUILD_TESTS)
    enable_testing()

    juce_add_console_app(MBoxCoreTests PRODUCT_NAME "MBoxCoreTests")

    target_sources(MBoxCoreTests
        PRIVATE
            Tests/Main.cpp
            Tests/MBoxTestUtilities.cpp
            Tests/MBoxAnalysisDatabaseTests.cpp
            Tests/MBoxAnalysisDspTests.cpp
            Tests/MBoxAnalysisEngineTests.cpp
            Tests/MBoxAnalysisProtocolTests.cpp
            Tests/MBoxRenderPathTests.cpp
            Tests/MBoxCoreFeatureTests.cpp
            Tests/MBoxLivePoolTests.cpp
            Tests/MBoxMidiDmxTests.cpp
            Tests/MBoxModelTests.cpp
            Tests/MBoxPerformanceTests.cpp
            Tests/MBoxPreRenderTests.cpp
            Tests/MBoxPluginScannerTests.cpp
            Tests/MBoxRendererTests.cpp
            Tests/MBoxServerTests.cpp
            Tests/MBoxStorageTests.cpp
            Tests/MBoxTimelineTests.cpp
            Tests/MBoxTunerTests.cpp
            Tests/UISessionTests.cpp
            Tests/UIAnalysisSessionTests.cpp
            Tests/UIWavSyncTests.cpp
            Applications/UI/WavSync.cpp
            Applications/UI/Session.cpp)  # the UI's Session, tested against the real library

    target_compile_definitions(MBoxCoreTests
        PRIVATE
            JUCE_UNIT_TESTS=1
            JUCE_MODAL_LOOPS_PERMITTED=1)  # the tests run the message loop with runDispatchLoopUntil

    target_link_libraries(MBoxCoreTests
        PRIVATE
            MBoxCoreEmbedded
            juce::juce_recommended_config_flags
            juce::juce_recommended_warning_flags)

    if(MBOX_SANITIZE_FLAGS)
        target_compile_options(MBoxCoreTests PRIVATE ${MBOX_SANITIZE_FLAGS})
        target_link_options(MBoxCoreTests PRIVATE -fsanitize=${MBOX_SANITIZE})

        # The audio callbacks get [[clang::nonblocking]] (MBoxRealtime.h); the compile-time
        # effect analysis would flag every unannotated call, so only the runtime checks run
        if(MBOX_SANITIZE STREQUAL "realtime")
            target_compile_definitions(MBoxCoreTests PRIVATE MBOX_REALTIME_SANITIZER=1)
            target_compile_options(MBoxCoreTests PRIVATE -Wno-function-effects)
        endif()
    endif()

    add_test(NAME MBoxCoreTests COMMAND MBoxCoreTests)
endif()

#===============================================================================
# Applications
#===============================================================================
if(MBOX_BUILD_RACK)
    add_subdirectory(Applications/Rack)
endif()

if(MBOX_BUILD_UI)
    add_subdirectory(Applications/UI)
endif()
