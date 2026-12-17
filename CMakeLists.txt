cmake_minimum_required(VERSION 3.28)
project(LuauFlow LANGUAGES C CXX)

if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR "LuauFlow Windows/Win64 builds require an MSVC ABI-compatible toolchain for /MD and _ITERATOR_DEBUG_LEVEL=0.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
option(BUILD_SHARED_LIBS "Build LuauFlowCore as a shared library" OFF)
include(CTest)
include(FetchContent)
find_package(Git REQUIRED)

set(luau_manifest "${CMAKE_CURRENT_SOURCE_DIR}/Tools/luau_version.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${luau_manifest}")
file(READ "${luau_manifest}" luau_lock)
string(JSON luau_tag GET "${luau_lock}" tag)
string(JSON luau_commit GET "${luau_lock}" commit)
string(JSON luau_repo GET "${luau_lock}" repo)
string(JSON vm_definition GET "${luau_lock}" build vm_definition)
string(JSON codegen_definition GET "${luau_lock}" build codegen_definition)
string(JSON api_linkage GET "${luau_lock}" build upstream_api_linkage)
string(JSON archive_count LENGTH "${luau_lock}" build archives)
math(EXPR last_archive "${archive_count} - 1")
foreach(index RANGE ${last_archive})
    string(JSON archive GET "${luau_lock}" build archives ${index})
    list(APPEND thirdparty_archives "${archive}")
endforeach()

if(WIN32)
    set(build_matrix windows)
    block()
        # Use the compiler's target macros for both Visual Studio and Ninja.
        set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
        try_compile(luauflow_win64_target SOURCE_FROM_CONTENT win64.cpp [=[
#if (!defined(_M_X64) && !defined(__x86_64__)) || defined(_M_ARM64EC) || defined(__arm64ec__)
#error LuauFlow requires an x86-64 compiler target on Windows.
#endif
static_assert(sizeof(void*) == 8, "LuauFlow requires 64-bit pointers on Windows.");
]=] NO_CACHE)
        if(NOT luauflow_win64_target)
            message(FATAL_ERROR "LuauFlow Win64 requires a 64-bit x86-64 compiler target. Select x64 in Visual Studio or use an x64 developer shell for Ninja.")
        endif()
    endblock()

    string(JSON CMAKE_MSVC_RUNTIME_LIBRARY GET "${luau_lock}" build windows cmake_runtime_library)
    string(JSON iterator_definition GET "${luau_lock}" build windows iterator_definition)
    string(JSON source_encoding GET "${luau_lock}" build windows source_encoding)
    add_compile_definitions("${iterator_definition}")
    add_compile_options("${source_encoding}")
    # CMake's MSVC defaults enable EHsc globally. Select EH per target instead.
    string(REGEX REPLACE "(^|[ \t])/EHsc([ \t]|$)" " " CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(build_matrix linux)
else()
    message(FATAL_ERROR "LuauFlow has no build matrix for target system '${CMAKE_SYSTEM_NAME}'. Supported targets are Windows/Win64 and Linux.")
endif()
set(LUAUFLOW_BUILD_MATRIX "${build_matrix}" CACHE INTERNAL "Luau build matrix for the configured target system")

string(JSON no_lto GET "${luau_lock}" build "${build_matrix}" no_lto)
string(JSON thirdparty_exceptions GET "${luau_lock}" build "${build_matrix}" thirdparty_exceptions)
string(JSON core_option_count LENGTH "${luau_lock}" build "${build_matrix}" core_options)
set(core_options "")
math(EXPR last_core_option "${core_option_count} - 1")
foreach(index RANGE ${last_core_option})
    string(JSON option_value GET "${luau_lock}" build "${build_matrix}" core_options ${index})
    list(APPEND core_options "${option_value}")
endforeach()

function(require_luau_commit source_dir)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${source_dir}" rev-parse --verify HEAD
        RESULT_VARIABLE git_result
        OUTPUT_VARIABLE actual_commit
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(NOT EXISTS "${source_dir}/.git" OR NOT EXISTS "${source_dir}/CMakeLists.txt"
        OR NOT git_result STREQUAL "0" OR NOT actual_commit STREQUAL luau_commit)
        message(FATAL_ERROR "Luau ${luau_tag} checkout at '${source_dir}' must be at ${luau_commit} (found '${actual_commit}').")
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" --no-optional-locks -C "${source_dir}" status --porcelain=v1 --untracked-files=all
        RESULT_VARIABLE git_result
        OUTPUT_VARIABLE git_status
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT git_result STREQUAL "0")
        message(FATAL_ERROR "Could not check the working tree of the Luau ${luau_tag} checkout at '${source_dir}'.")
    endif()
    if(NOT git_status STREQUAL "")
        message(FATAL_ERROR "Luau ${luau_tag} checkout at '${source_dir}' must have a clean working tree.\n${git_status}")
    endif()
endfunction()

set(LUAUFLOW_LUAU_SOURCE_DIR "$ENV{LUAUFLOW_LUAU_SOURCE_DIR}" CACHE PATH "Path to a Git checkout of pinned Luau")
set(luau_source_dir "${LUAUFLOW_LUAU_SOURCE_DIR}")
set(cached_luau "${CMAKE_CURRENT_SOURCE_DIR}/.cache/luau-${luau_tag}")
if(luau_source_dir STREQUAL "" AND EXISTS "${cached_luau}")
    set(luau_source_dir "${cached_luau}")
endif()

set(LUAU_BUILD_CLI OFF)
set(LUAU_BUILD_TESTS OFF)
set(LUAU_BUILD_WEB OFF)
set(LUAU_BUILD_SHARED OFF)
set(LUAU_STATIC_CRT OFF)
# Use C++ linkage to the potentially throwing upstream APIs, behind our C bridge.
if(api_linkage STREQUAL "C++")
    set(LUAU_EXTERN_C OFF)
else()
    message(FATAL_ERROR "LuauFlowThirdPartyBridge requires C++ linkage for the upstream APIs.")
endif()
# Honor the options above in the upstream subproject.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
if(NOT luau_source_dir STREQUAL "")
    get_filename_component(luau_source_dir "${luau_source_dir}" ABSOLUTE)
    require_luau_commit("${luau_source_dir}")
    add_subdirectory("${luau_source_dir}" "${CMAKE_CURRENT_BINARY_DIR}/luau" EXCLUDE_FROM_ALL)
else()
    if(FETCHCONTENT_SOURCE_DIR_LUAU)
        require_luau_commit("${FETCHCONTENT_SOURCE_DIR_LUAU}")
    endif()
    FetchContent_Declare(luau GIT_REPOSITORY "${luau_repo}" GIT_TAG "${luau_commit}" EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(luau)
    set(luau_source_dir "${luau_SOURCE_DIR}")
    require_luau_commit("${luau_source_dir}")
endif()
message(STATUS "Luau ${luau_tag} (${luau_commit}): ${luau_source_dir}")

target_compile_definitions(Luau.VM PUBLIC "${vm_definition}")
target_compile_definitions(Luau.CodeGen PRIVATE "${codegen_definition}")

add_library(LuauFlowThirdPartyBridge STATIC thirdparty/luauflow_thirdparty_bridge.cpp)
target_include_directories(LuauFlowThirdPartyBridge PUBLIC thirdparty)
target_link_libraries(LuauFlowThirdPartyBridge PRIVATE Luau.Compiler Luau.CodeGen Luau.VM)

foreach(target IN LISTS thirdparty_archives)
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION FALSE)
    target_compile_options(${target} PRIVATE "${thirdparty_exceptions}" "${no_lto}")
endforeach()

set(luauflow_sources
    src/buffer.cpp
    src/c_api.cpp
    src/debug.cpp
    src/determinism/ast_check.cpp
    src/determinism/fixed_math.cpp
    src/determinism/replay.cpp
    src/determinism/rng.cpp
    src/determinism/sha256.cpp
    src/determinism/sim.cpp
    src/handle.cpp
    src/name_table.cpp
    src/presentation.cpp
    src/policy.cpp
    src/runtime.cpp
    src/schema.cpp
    src/version.cpp
    src/vm.cpp
    src/numeric_formula.cpp
)
# Both default outputs consume the same native objects, including c_api.cpp.
# The opt-in legacy C++ DLL requires separate export decorations.
function(luauflow_compile target)
    target_compile_features(${target} PUBLIC cxx_std_20)
    target_include_directories(${target} PUBLIC include)
    target_link_libraries(${target} PRIVATE LuauFlowThirdPartyBridge Luau.VM Luau.CodeGen)
    target_compile_options(${target} PRIVATE ${core_options} "${no_lto}")
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION FALSE)
endfunction()
add_library(LuauFlowObjects OBJECT ${luauflow_sources})
luauflow_compile(LuauFlowObjects)
if(BUILD_SHARED_LIBS)
    add_library(LuauFlowCore SHARED ${luauflow_sources})
    target_compile_definitions(LuauFlowCore PUBLIC LUAUFLOW_SHARED PRIVATE LUAUFLOW_BUILDING_CORE)
else()
    add_library(LuauFlowCore STATIC $<TARGET_OBJECTS:LuauFlowObjects>)
endif()
luauflow_compile(LuauFlowCore)

add_library(LuauFlowCShared SHARED $<TARGET_OBJECTS:LuauFlowObjects>)
luauflow_compile(LuauFlowCShared)
set_target_properties(LuauFlowCShared PROPERTIES OUTPUT_NAME luauflow)
# The positive export list also hides symbols pulled in from third-party archives.
set(c_header "${CMAKE_CURRENT_SOURCE_DIR}/include/luauflow/c_api.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${c_header}")
file(STRINGS "${c_header}" declarations REGEX "^LF_C_API ")
foreach(decl IN LISTS declarations)
    string(REGEX MATCH "lf_[a-z0-9_]+\\(" symbol "${decl}")
    if(NOT symbol)
        message(FATAL_ERROR "Missing C export name in ${decl}")
    endif()
    string(REPLACE "(" "" symbol "${symbol}")
    list(APPEND c_exports "${symbol}")
endforeach()
if(WIN32)
    list(JOIN c_exports "\n    " symbols)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/luauflow.def" "EXPORTS\n    ${symbols}\n")
    target_sources(LuauFlowCShared PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/luauflow.def")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(JOIN c_exports ";\n    " symbols)
    set(export_map "${CMAKE_CURRENT_BINARY_DIR}/luauflow.map")
    file(WRITE "${export_map}" "{ global:\n    ${symbols};\n  local: *;\n};\n")
    target_link_options(LuauFlowCShared PRIVATE "LINKER:--version-script=${export_map}" "LINKER:--no-undefined")
    set_property(TARGET LuauFlowCShared APPEND PROPERTY LINK_DEPENDS "${export_map}")
endif()

add_library(LuauFlowReplayFixture STATIC tools_native/replay_fixture.cpp)
target_link_libraries(LuauFlowReplayFixture PUBLIC LuauFlowCore)
target_compile_options(LuauFlowReplayFixture PRIVATE ${core_options} "${no_lto}")
add_executable(LuauFlowReplay tools_native/replay_main.cpp)
target_link_libraries(LuauFlowReplay PRIVATE LuauFlowReplayFixture)
target_compile_options(LuauFlowReplay PRIVATE ${core_options} "${no_lto}")

add_executable(LuauFlowCompiler tools_native/compiler_main.cpp)
target_link_libraries(LuauFlowCompiler PRIVATE LuauFlowThirdPartyBridge LuauFlowCore)
target_compile_options(LuauFlowCompiler PRIVATE ${core_options} "${no_lto}")

if(BUILD_TESTING)
    find_package(Threads REQUIRED)
    add_executable(LuauFlowCSharedTest tests/test_c_shared.cpp)
    target_link_libraries(LuauFlowCSharedTest PRIVATE LuauFlowCShared)
    # This external C++ consumer uses the standard filesystem and links exclusively through the C ABI.
    target_compile_options(LuauFlowCSharedTest PRIVATE "${thirdparty_exceptions}")
    add_test(NAME CApi.SharedHost COMMAND LuauFlowCSharedTest "${CMAKE_CURRENT_BINARY_DIR}/host-oracle.bin")

    add_executable(LuauFlowNumericFormulaTest tests/test_numeric_formula.cpp)
    target_link_libraries(LuauFlowNumericFormulaTest PRIVATE LuauFlowCore Threads::Threads)
    if(NOT BUILD_SHARED_LIBS)
        target_link_libraries(LuauFlowNumericFormulaTest PRIVATE Luau.VM)
    endif()
    target_compile_options(LuauFlowNumericFormulaTest PRIVATE ${core_options})

    # Compile fixtures with the shipping tool so the test does not pull in the bridge's VM dependency.
    set(numeric_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/numeric-test/$<CONFIG>")
    set(numeric_formula_source "${numeric_fixture_dir}/numeric.luau")
    file(GENERATE OUTPUT "${numeric_formula_source}" CONTENT "return function(x) return math.floor(x) end\n")
    file(GLOB numeric_framework_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Scripts/LuauFlow/*.luau")
    set(numeric_core_source "${CMAKE_CURRENT_SOURCE_DIR}/Scripts/Generated/Core.buffer.gen.luau")
    foreach(source IN ITEMS ${numeric_framework_sources} "${numeric_core_source}" "${numeric_formula_source}")
        set(fixture_module luauflow)
        set(compile_args --opt 1)
        if(source STREQUAL numeric_formula_source)
            set(compile_args --numeric-formula)
        elseif(source STREQUAL numeric_core_source)
            set(fixture_module luauflow-gen)
        endif()
        get_filename_component(filename "${source}" NAME)
        set(bytecode "${numeric_fixture_dir}/${fixture_module}/${filename}c")
        add_custom_command(OUTPUT "${bytecode}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${numeric_fixture_dir}/${fixture_module}"
            COMMAND LuauFlowCompiler --input "${source}" --output "${bytecode}" ${compile_args}
            DEPENDS LuauFlowCompiler "${source}"
            VERBATIM)
        list(APPEND numeric_fixture_bytecode "${bytecode}")
    endforeach()
    add_custom_target(LuauFlowNumericFormulaBytecode DEPENDS ${numeric_fixture_bytecode})
    add_dependencies(LuauFlowNumericFormulaTest LuauFlowNumericFormulaBytecode)
    target_compile_definitions(LuauFlowNumericFormulaTest PRIVATE LUAUFLOW_NUMERIC_FIXTURE_DIR="${numeric_fixture_dir}")
    add_test(NAME Core.NumericFormulaEvalAndSandbox COMMAND LuauFlowNumericFormulaTest)

    add_executable(LuauFlowToolchainTest tests/test_toolchain.cpp)
    target_link_libraries(LuauFlowToolchainTest PRIVATE LuauFlowCore LuauFlowThirdPartyBridge Luau.VM)
    target_compile_options(LuauFlowToolchainTest PRIVATE ${core_options})
    add_test(NAME Core.Toolchain COMMAND LuauFlowToolchainTest)

    add_executable(LuauFlowCoreDataTest tests/test_core_data.cpp)
    target_link_libraries(LuauFlowCoreDataTest PRIVATE LuauFlowCore Threads::Threads)
    if(NOT BUILD_SHARED_LIBS)
        # The VM must be created and used by the same copy of the Luau static library.
        target_link_libraries(LuauFlowCoreDataTest PRIVATE Luau.VM)
    endif()
    target_compile_options(LuauFlowCoreDataTest PRIVATE ${core_options})
    add_test(NAME Core.CoreData COMMAND LuauFlowCoreDataTest)

    add_executable(LuauFlowRuntimeCapiTest tests/test_runtime_capi.cpp)
    target_link_libraries(LuauFlowRuntimeCapiTest PRIVATE LuauFlowCore)
    target_compile_options(LuauFlowRuntimeCapiTest PRIVATE ${core_options})
    add_test(NAME Core.RuntimeCAPI COMMAND LuauFlowRuntimeCapiTest)
    set_tests_properties(Core.RuntimeCAPI PROPERTIES TIMEOUT 30)

    add_executable(LuauFlowPerf tests/performance.cpp)
    target_link_libraries(LuauFlowPerf PRIVATE LuauFlowCore Threads::Threads)
    target_compile_options(LuauFlowPerf PRIVATE ${core_options})
    add_test(NAME Core.PerformanceTrace COMMAND LuauFlowPerf trace 100 1 5 300 0 0 0 1 0 0)
    set_tests_properties(Core.PerformanceTrace PROPERTIES TIMEOUT 30)

    add_executable(LuauFlowCoreAcceptanceTest
        tests/test_extended_types.cpp
        tests/test_batches.cpp
        tests/test_core_acceptance.cpp
        tests/test_actions.cpp
        tests/test_protocol.cpp
        tests/test_debugger.cpp
        tests/test_hot_reload.cpp
        tests/test_mapping.cpp
        tests/test_gc_controller.cpp
        tests/test_gc_pressure.cpp
    )
    target_link_libraries(LuauFlowCoreAcceptanceTest PRIVATE LuauFlowCore)
    if(NOT BUILD_SHARED_LIBS)
        # The debugger test inspects references in the registry of the core's own VM.
        target_link_libraries(LuauFlowCoreAcceptanceTest PRIVATE Luau.VM)
    endif()
    target_compile_options(LuauFlowCoreAcceptanceTest PRIVATE ${core_options})
    set(acceptance_tests
        Protocol.FullCoreSchema
        Protocol.CrossLangBinaryFixture
        Protocol.ExtendedTypesAndStrictReject
        Core.SchedulerWithoutPresentationAndZeroGC
        Core.CompletionAuthorityMatrix
        Core.RuntimeIsolation
        Core.RuntimePolicies
        Core.RuntimeQueueConfig
        Core.CancellationAndHandoff
        Core.CAbiCallbackGuards
        Core.LookAtInvalidation
        Core.ConfigValidationAndPresets
        Core.MultiFrameWithGC
        Core.GrowTwiceAndExactOverflow
        Core.FrameErrorFaultsRuntime
        Core.SyncFailureReceiptInDispatch
        Core.CAbiSmoke
        Core.OomProtectedBoundary
        Core.NativeFramePreflight
        Core.EventConsumerSelection
        Core.MessageMapDefinition
        Core.MessageMapReference
        Core.MessageMapReload
        Core.MessageMapInvalidSchema
        Core.BufferMappedRoundtrip10K
        Core.BufferMappedTransform10K
        Core.MessageMapDifferentLayouts
        Core.MessageMapSingleRow
        Core.MessageMapMixedDispatch
        Core.MessageMapPartialFailure
        Core.MessageMapPolicy
        Core.MessageMapIsolation
        Core.FrameworkDriverCompatibility
        Core.BufferRoundtrip10K
        Core.BufferBatchView10K
        Core.BufferBatchForward10K
        Core.MixedBatchDispatch
        Core.BatchLifetime
        Core.BatchOverflow
        Core.BatchFixedLayouts
        Core.SchemaHashPolicies
        Core.HotReloadAtomicTransaction
        Core.DebuggerPausedThreadStack
        Core.HandleGenerationAndPayload
        Core.GhostTokenAndConcurrentWait
        Core.EventPayloadSnapshot
        Core.EntityErrorIsolation
        Core.WatchdogAndErrorIsolation
        Core.WatchdogClockSampling
        Core.WatchdogPhaseBudgets
        Core.WatchdogReloadRollback
        Core.ModuleLoadTiming
        Core.TimerOrdering
        Core.AdaptiveGC
        Core.GCAdaptiveLowPressure
        Core.GCAdaptiveSustainedAllocation
        Core.GCAdaptiveBurstRecovery
        Core.GCAdaptiveMemoryLimit
        Core.GCAdaptiveMultiRuntime
        Core.GCAdaptiveLifecycle
        Core.GCFixedDeterministicCompatibility
        Core.GCLargeLiveHeap
        Core.GCLargeTableTraversal
        Core.GCCoroutineStackPressure
        Core.GCAtomicPressure
        Core.GCSweepPressure
        Core.GCBurstLifecycle
        Core.GCAssistTransfer
        Core.GCMultiRuntimeIsolation
        Core.Soak10MinGC
    )
    foreach(test IN LISTS acceptance_tests)
        add_test(NAME ${test} COMMAND LuauFlowCoreAcceptanceTest ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 30)
    endforeach()
    set_tests_properties(Core.Soak10MinGC PROPERTIES RUN_SERIAL TRUE)

    add_executable(LuauFlowDeterminismTest tests/test_determinism.cpp)
    target_link_libraries(LuauFlowDeterminismTest PRIVATE LuauFlowReplayFixture LuauFlowThirdPartyBridge Luau.VM Threads::Threads)
    target_compile_options(LuauFlowDeterminismTest PRIVATE ${core_options})
    foreach(test Det.WhitelistAndAstGuard Det.FixedPointVectors Det.WorkerShuffleAndLifecycleOrder Det.10KFramesHashMatch)
        add_test(NAME ${test} COMMAND LuauFlowDeterminismTest ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 30)
    endforeach()

    # Compile the public header as C11 in both static and shared configurations.
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/test_c_api_header.c"
        CONTENT "#include \"luauflow/c_api.h\"\n_Static_assert(sizeof(LfActionTicketC) == 24, \"ticket layout\");\n")
    add_library(LuauFlowCHeaderTest OBJECT "${CMAKE_CURRENT_BINARY_DIR}/test_c_api_header.c")
    target_link_libraries(LuauFlowCHeaderTest PRIVATE LuauFlowCore)
    set_target_properties(LuauFlowCHeaderTest PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    if(MSVC)
        target_compile_options(LuauFlowCHeaderTest PRIVATE /W4 /WX)
    else()
        target_compile_options(LuauFlowCHeaderTest PRIVATE -Wall -Wextra -Werror)
    endif()
endif()

install(TARGETS ${thirdparty_archives} ARCHIVE DESTINATION lib COMPONENT LuauFlowThirdParty)
foreach(module Common Ast Bytecode Compiler CodeGen VM)
    install(DIRECTORY "${luau_source_dir}/${module}/include/" DESTINATION include COMPONENT LuauFlowThirdParty)
endforeach()
install(FILES thirdparty/luauflow_thirdparty_bridge.h DESTINATION include COMPONENT LuauFlowThirdParty)
install(FILES "${luau_source_dir}/LICENSE.txt" "${luau_source_dir}/lua_LICENSE.txt"
    DESTINATION . COMPONENT LuauFlowThirdParty)
