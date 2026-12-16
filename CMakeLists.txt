cmake_minimum_required(VERSION 3.24)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "shared/version.h")
file(STRINGS "shared/version.h" CHEEKY_VERSION_LINE REGEX "^#define CHEEKY_VERSION ")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" CHEEKY_VERSION "${CHEEKY_VERSION_LINE}")

project(
    CheekyFoveatedDLSS
    VERSION ${CHEEKY_VERSION}
    DESCRIPTION "Foveated DLSS-SR and DLSS-NR ReShade add-on"
    LANGUAGES C CXX
)

if(NOT WIN32)
    message(FATAL_ERROR "CheekyFoveatedDLSS supports Windows only")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "CheekyFoveatedDLSS must be built for x64")
endif()

# Shows the settings listed as debug-only in uevr/settings_io.cpp.
option(CHEEKY_DEBUG_CONTROLS "Offer debug-only settings in the menus" OFF)
if(CHEEKY_DEBUG_CONTROLS)
    add_compile_definitions(CHEEKY_DEBUG_CONTROLS)
endif()

file(
    GLOB CHEEKY_FOVEATED_DLSS_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
)

list(
    APPEND CHEEKY_FOVEATED_DLSS_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/shared/gaze_math.cpp"
)

list(
    APPEND CHEEKY_FOVEATED_DLSS_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/minhook/src/buffer.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/minhook/src/hook.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/minhook/src/trampoline.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/minhook/src/hde/hde64.c"
)

add_library(CheekyFoveatedDLSS MODULE ${CHEEKY_FOVEATED_DLSS_SOURCES})

target_compile_features(CheekyFoveatedDLSS PRIVATE cxx_std_20)
target_include_directories(
    CheekyFoveatedDLSS
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/imgui"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/minhook/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/deps/minhook/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/shared"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openvr/include"
)
target_compile_definitions(
    CheekyFoveatedDLSS
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
)

target_link_libraries(
    CheekyFoveatedDLSS
    PRIVATE
        d3d11
        d3d12
        d3dcompiler
        dxgi
        dxguid
        shell32
        version
)

set_target_properties(
    CheekyFoveatedDLSS
    PROPERTIES
        CXX_EXTENSIONS OFF
        PREFIX ""
        OUTPUT_NAME "CheekyFoveatedDLSS"
        SUFFIX ".addon64"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)

if(MSVC)
    target_compile_options(
        CheekyFoveatedDLSS
        PRIVATE
            /W4
            /permissive-
            /utf-8
    )
endif()

add_library(
    CheekyOpenXRLayer
    MODULE
        "${CMAKE_CURRENT_SOURCE_DIR}/openxr_layer/openxr_layer.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/openxr_layer/openxr_layer.rc"
        "${CMAKE_CURRENT_SOURCE_DIR}/openxr_layer/dlssg_worker.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/openxr_layer/fg_focus.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shared/gaze_math.cpp"
)
target_compile_features(CheekyOpenXRLayer PRIVATE cxx_std_20)
target_include_directories(
    CheekyOpenXRLayer
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/shared"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr/include"
)
target_compile_definitions(
    CheekyOpenXRLayer
    PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
)
target_link_libraries(CheekyOpenXRLayer PRIVATE d3d11 d3d12 d3dcompiler dxgi dxguid version)
target_link_libraries(CheekyOpenXRLayer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngx-sdk/nvsdk_ngx_s$<$<CONFIG:Debug>:_dbg>.lib")
set_target_properties(
    CheekyOpenXRLayer
    PROPERTIES
        CXX_EXTENSIONS OFF
        PREFIX ""
        OUTPUT_NAME "CheekyOpenXRLayer"
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC)
    target_compile_options(
        CheekyOpenXRLayer PRIVATE /W4 /permissive- /utf-8
    )
endif()

add_custom_command(
    TARGET CheekyOpenXRLayer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/openxr_layer/XR_APILAYER_CHEEKY_foveated_dlss.json"
        "$<TARGET_FILE_DIR:CheekyOpenXRLayer>/XR_APILAYER_CHEEKY_foveated_dlss.json"
)

enable_testing()
add_executable(CheekyAppQuadViewsTests tests/app_quad_views_tests.cpp)
target_compile_features(CheekyAppQuadViewsTests PRIVATE cxx_std_20)
add_test(NAME CheekyAppQuadViewsTests COMMAND CheekyAppQuadViewsTests)
add_executable(CheekyStereoGazeTests tests/stereo_gaze_test.cpp shared/gaze_math.cpp)
target_compile_features(CheekyStereoGazeTests PRIVATE cxx_std_20)
target_include_directories(CheekyStereoGazeTests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/shared" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr/include")
target_compile_definitions(CheekyStereoGazeTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
add_test(NAME CheekyStereoGazeTests COMMAND CheekyStereoGazeTests)
add_executable(CheekyQuadD3D12ShaderTests tests/quad_d3d12_shader_tests.cpp src/d3d12_output_contract.cpp)
target_compile_features(CheekyQuadD3D12ShaderTests PRIVATE cxx_std_20)
target_compile_definitions(CheekyQuadD3D12ShaderTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(CheekyQuadD3D12ShaderTests PRIVATE d3d12 d3dcompiler dxgi)
add_test(NAME CheekyQuadD3D12ShaderTests COMMAND CheekyQuadD3D12ShaderTests)
add_subdirectory(tests/openxr_binding)
add_executable(
    CheekyTests
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/gaze_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/vulkan_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_api.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_gpu.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_observer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_backend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_calibration.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_peripheral.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_nr.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan_nr_runtime.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/nr_runtime_module.cpp"

    "${CMAKE_CURRENT_SOURCE_DIR}/tests/eye_calibration_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/openxr_calibration_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/openxr_input_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/eye_calibration.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/eye_calibration_d3d12.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/d3d12_composite_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/debug_exposure_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/d3d11_binding_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d11_backend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/motion_resample_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/d3d12_history_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/d3d12_safety_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12_backend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/crop_motion.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/support_summary_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/nr_processing_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/nr_lifetime_tests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dlss_nr_lifetime.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dlss_nr_input.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/shared/gaze_math.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/foveation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gaze_policy.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12_ngx_dispatch.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fg_capture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/d3d12_output_contract.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/diagnostics.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dlss_nr_contract.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gaze_foveation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/settings.cpp"
)
add_library(CheekyFakeRealVR MODULE tests/fake_ngx_core.cpp tests/fake_ngx_core.rc)
target_compile_features(CheekyFakeRealVR PRIVATE cxx_std_20)
target_include_directories(CheekyFakeRealVR PRIVATE src)
target_compile_definitions(CheekyFakeRealVR PRIVATE CHEEKY_FAKE_REALVR WIN32_LEAN_AND_MEAN NOMINMAX)
set_target_properties(CheekyFakeRealVR PROPERTIES PREFIX "" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures")
if(MSVC)
    target_link_options(CheekyFakeRealVR PRIVATE /OPT:NOICF)
endif()
add_dependencies(CheekyTests CheekyOpenXRLayer CheekyFakeRealVR)
target_link_libraries(CheekyTests PRIVATE d3d11 d3d12 dxgi d3dcompiler)
target_compile_features(CheekyTests PRIVATE cxx_std_20)
target_compile_definitions(CheekyTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_include_directories(
    CheekyTests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/shared"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
set_target_properties(
    CheekyTests PROPERTIES
        CXX_EXTENSIONS OFF
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC)
    target_compile_options(CheekyTests PRIVATE /W4 /permissive- /utf-8)
endif()
add_test(NAME CheekyGazeTests COMMAND CheekyTests)
add_test(NAME CheekyHookPath COMMAND CheekyTests --hook-path)
add_test(NAME CheekyOpenXRInputTests COMMAND CheekyTests --openxr-input)
add_test(NAME CheekyManualGaze COMMAND CheekyTests --manual-gaze)
add_test(NAME CheekyViewActivity COMMAND CheekyTests --view-activity)
add_test(NAME CheekyIndependentGazeOn COMMAND CheekyTests --openxr-independent-on)
add_test(NAME CheekyIndependentGazeOff COMMAND CheekyTests --openxr-independent-off)
add_test(NAME CheekyStereoSupportTests COMMAND CheekyTests --stereo-support)
set_tests_properties(CheekyStereoSupportTests PROPERTIES TIMEOUT 60)
add_test(NAME CheekyMixedCalibrationTests COMMAND CheekyTests --mixed-calibration)
set_tests_properties(CheekyMixedCalibrationTests PROPERTIES TIMEOUT 60)
add_test(NAME CheekyCropCalibrationTests COMMAND CheekyTests --crop-calibration)
set_tests_properties(CheekyCropCalibrationTests PROPERTIES TIMEOUT 60)
add_test(NAME CheekyRetainedCalibrationTests COMMAND CheekyTests --retained-calibration)
add_test(NAME CheekyLibOVRPolicy COMMAND CheekyTests --libovr-policy)
add_test(NAME CheekyLibOVRTransfer COMMAND CheekyTests --libovr-transfer)
add_test(NAME CheekyLibOVRAERCalibration COMMAND CheekyTests --libovr-aer-calibration)
add_test(NAME CheekyCalibrationSearch COMMAND CheekyTests --calibration-search)
add_test(NAME CheekyCalibrationModesTests COMMAND CheekyTests --calibration-modes)
add_test(NAME CheekyCalibrationIncompleteTests COMMAND CheekyTests --calibration-incomplete)
set_tests_properties(CheekyCalibrationModesTests PROPERTIES TIMEOUT 120)
set_tests_properties(CheekyRetainedCalibrationTests PROPERTIES TIMEOUT 120)
add_test(NAME CheekyNrLifetimeTests COMMAND CheekyTests --nr-lifetime)
add_test(NAME CheekyNrLifetimeTestsNoDebugLayer COMMAND CheekyTests --nr-lifetime)
set_tests_properties(CheekyNrLifetimeTestsNoDebugLayer PROPERTIES
    ENVIRONMENT "CHEEKY_NR_TEST_NO_DEBUG_LAYER=1")

add_executable(CheekyNrObserverTests
    tests/nr_observer_tests.cpp tests/nr_lifetime_tests.cpp tests/d3d12_composite_tests.cpp
    src/dlss_nr_lifetime.cpp src/dlss_nr_input.cpp src/dlss_nr_contract.cpp
    src/d3d12_output_contract.cpp src/foveation.cpp src/settings.cpp src/graphics_observer.cpp
    src/d3d12_ngx_dispatch.cpp
    src/fg_capture.cpp
    third_party/reshade/deps/minhook/src/buffer.c
    third_party/reshade/deps/minhook/src/hook.c
    third_party/reshade/deps/minhook/src/trampoline.c
    third_party/reshade/deps/minhook/src/hde/hde64.c)
target_compile_features(CheekyNrObserverTests PRIVATE cxx_std_20)
target_compile_definitions(CheekyNrObserverTests PRIVATE CHEEKY_NR_NATIVE_OBSERVER WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_include_directories(CheekyNrObserverTests PRIVATE src shared third_party/reshade/deps/minhook/include)
target_link_libraries(CheekyNrObserverTests PRIVATE d3d11 d3d12 dxgi d3dcompiler)
set_target_properties(CheekyNrObserverTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
if(MSVC)
    target_compile_options(CheekyNrObserverTests PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
add_test(NAME CheekyNrObserverTests COMMAND CheekyNrObserverTests)
add_test(NAME CheekyNrObserverOpaqueVR COMMAND CheekyNrObserverTests --opaque-vr)
add_test(NAME CheekyNrObserverCopyMetadata COMMAND CheekyNrObserverTests --copy-metadata)
foreach(proxy reshade streamline)
    add_test(NAME CheekyNrObserver-${proxy} COMMAND CheekyNrObserverTests --wrapped-${proxy})
endforeach()
add_test(NAME CheekyNrObserverTestsNoDebugLayer COMMAND CheekyNrObserverTests)
set_tests_properties(CheekyNrObserverTestsNoDebugLayer PROPERTIES
    ENVIRONMENT "CHEEKY_NR_TEST_NO_DEBUG_LAYER=1")

add_executable(CheekyCtl tools/cheeky-ctl/main.cpp uevr/settings_io.cpp src/settings.cpp src/foveation.cpp)
target_compile_features(CheekyCtl PRIVATE cxx_std_20)
target_compile_definitions(CheekyCtl PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_include_directories(CheekyCtl PRIVATE src shared uevr)
target_link_libraries(CheekyCtl PRIVATE advapi32 crypt32 ole32 shell32 version wintrust)
set_target_properties(CheekyCtl PROPERTIES OUTPUT_NAME cheeky-ctl CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(CheekyCompanion WIN32 companion/main.cpp companion/ui/canvas.cpp companion/companion.rc
    companion/companion.manifest uevr/settings_io.cpp src/settings.cpp src/foveation.cpp)
target_compile_features(CheekyCompanion PRIVATE cxx_std_20)
target_compile_definitions(CheekyCompanion PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_include_directories(CheekyCompanion PRIVATE src shared uevr)
target_link_libraries(CheekyCompanion PRIVATE advapi32 comdlg32 crypt32 d2d1 dwmapi dwrite gdi32 ole32 shell32 user32 version wintrust)
set_target_properties(CheekyCompanion PROPERTIES CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(CHEEKY_BUILD_UEVR "Build the UEVR plugin, resident runtime and host harness" ON)
option(CHEEKY_BUILD_STANDALONE "Build standalone DXGI and OptiScaler ASI integrations" ON)
if(CHEEKY_BUILD_UEVR OR CHEEKY_BUILD_STANDALONE)
    set(CHEEKY_RUNTIME_SOURCES ${CHEEKY_FOVEATED_DLSS_SOURCES})
    list(FILTER CHEEKY_RUNTIME_SOURCES EXCLUDE REGEX "/(addon|support_report)\\.cpp$")
    add_library(CheekyFoveatedDLSSRuntime MODULE ${CHEEKY_RUNTIME_SOURCES}
        uevr/runtime.cpp uevr/settings_io.cpp)
    target_compile_features(CheekyFoveatedDLSSRuntime PRIVATE cxx_std_20)
    target_compile_definitions(CheekyFoveatedDLSSRuntime PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_include_directories(CheekyFoveatedDLSSRuntime PRIVATE src shared uevr
        third_party/openvr/include third_party/reshade/deps/minhook/include)
    target_link_libraries(CheekyFoveatedDLSSRuntime PRIVATE d3d11 d3d12 d3dcompiler dxgi dxguid version)
    set_target_properties(CheekyFoveatedDLSSRuntime PROPERTIES CXX_EXTENSIONS OFF PREFIX ""
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/CheekyFoveatedDLSS"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/CheekyFoveatedDLSS")
    if(MSVC)
        target_compile_options(CheekyFoveatedDLSSRuntime PRIVATE /W4 /permissive- /utf-8)
    endif()
endif()
if(CHEEKY_BUILD_UEVR)
    add_library(CheekyFoveatedDLSSUEVR MODULE uevr/plugin.cpp)
    add_executable(CheekyUEVRTests tests/uevr_tests.cpp tests/late_attach_tests.cpp uevr/settings_io.cpp src/settings.cpp src/foveation.cpp
        third_party/reshade/deps/minhook/src/buffer.c third_party/reshade/deps/minhook/src/hook.c
        third_party/reshade/deps/minhook/src/trampoline.c third_party/reshade/deps/minhook/src/hde/hde64.c)
    add_library(CheekyFakeNGX MODULE tests/fake_ngx.cpp)
    add_library(CheekyFakeStreamline MODULE tests/fake_streamline.cpp)
    add_library(CheekyFakeOpenVR MODULE tests/fake_openvr.cpp)
    foreach(fixture CheekyFakeNGX CheekyFakeStreamline CheekyFakeOpenVR)
        target_compile_features(${fixture} PRIVATE cxx_std_20)
        target_include_directories(${fixture} PRIVATE src)
        target_compile_definitions(${fixture} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        set_target_properties(${fixture} PROPERTIES PREFIX "" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures")
        if(MSVC)
            target_link_options(${fixture} PRIVATE /OPT:NOICF)
        endif()
    endforeach()
    set_target_properties(CheekyFakeNGX PROPERTIES OUTPUT_NAME "nvngx_dlss")
    set_target_properties(CheekyFakeStreamline PROPERTIES OUTPUT_NAME "sl.interposer")
    set_target_properties(CheekyFakeOpenVR PROPERTIES OUTPUT_NAME "openvr_api")
    foreach(target CheekyFoveatedDLSSUEVR CheekyUEVRTests)
        target_compile_features(${target} PRIVATE cxx_std_20)
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
        target_include_directories(${target} PRIVATE src shared uevr third_party/uevr/include
            third_party/openvr/include third_party/reshade/deps/minhook/include)
        target_link_libraries(${target} PRIVATE d3d11 d3d12 d3dcompiler dxgi dxguid)
        set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF PREFIX ""
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
        if(MSVC)
            target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        endif()
    endforeach()
    set_target_properties(CheekyFoveatedDLSSRuntime PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/CheekyFoveatedDLSS"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/CheekyFoveatedDLSS")
    set_target_properties(CheekyFoveatedDLSSUEVR PROPERTIES OUTPUT_NAME "CheekyFoveatedDLSS"
        ARCHIVE_OUTPUT_NAME "CheekyFoveatedDLSSUEVR" PDB_NAME "CheekyFoveatedDLSSUEVR")
    add_dependencies(CheekyFoveatedDLSSUEVR CheekyFoveatedDLSSRuntime)
    add_dependencies(CheekyUEVRTests CheekyFoveatedDLSSUEVR CheekyFakeNGX CheekyFakeStreamline CheekyFakeOpenVR CheekyFakeRealVR)
    add_test(NAME CheekyUEVRHost COMMAND CheekyUEVRTests)
    add_test(NAME CheekyUEVRLoaderLifecycle COMMAND CheekyUEVRTests --loader-lifecycle)
    add_test(NAME CheekyUEVRLoaderMissing COMMAND CheekyUEVRTests --loader-missing)
    add_test(NAME CheekyUEVRFgControls COMMAND CheekyUEVRTests --fg-controls)
    find_program(CHEEKY_LUA_EXECUTABLE NAMES lua54 lua)
    if(CHEEKY_LUA_EXECUTABLE)
        add_test(NAME CheekyUEVRLuaLoader COMMAND "${CHEEKY_LUA_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/uevr_loader_tests.lua"
            "${CMAKE_CURRENT_SOURCE_DIR}/uevr/scripts/cheeky_foveated_dlss.lua")
    endif()
    add_test(NAME CheekyUEVROwnership COMMAND CheekyUEVRTests --conflict)
    add_test(NAME CheekyUEVRDX11 COMMAND CheekyUEVRTests --dx11)
    foreach(abi 022 027 028 029)
        add_test(NAME CheekyOpenVRLate-${abi} COMMAND CheekyUEVRTests --openvr-late-${abi})
    endforeach()
    foreach(mode dx11 dx11-c dx12 dx12-c streamline streamline-dx11)
        add_test(NAME CheekyLateAttach-${mode} COMMAND CheekyUEVRTests --late-${mode})
        add_test(NAME CheekyHigherHook-${mode} COMMAND CheekyUEVRTests --late-${mode} --higher-hook)
    endforeach()
    foreach(mode dx11 dx11-c dx12 dx12-c streamline streamline-c streamline-dx11)
        add_test(NAME CheekyGraphicsOta-${mode} COMMAND CheekyUEVRTests --late-${mode} --ota-runtime)
    endforeach()
    foreach(mode dx11 dx11-c streamline-dx11 dx12 dx12-c streamline)
        add_test(NAME CheekyInactiveAfw-${mode} COMMAND CheekyUEVRTests --late-${mode} --inactive-afw)
    endforeach()
    foreach(mode native native-c streamline missing-lower public-first public-first-c ota ota-c ota-streamline ota-ambiguous)
        add_test(NAME CheekyAfw-${mode} COMMAND CheekyUEVRTests --afw-${mode})
        add_test(NAME CheekyRealVR-${mode} COMMAND CheekyUEVRTests --realvr-${mode})
    endforeach()
    foreach(mode native native-c streamline missing-lower ota ota-c ota-streamline ota-ambiguous dx12-rr dx12-rr-c dx12-rr-ota dx12-rr-streamline dx12-rr-streamline-c dx12-rr-ota-streamline)
        add_test(NAME CheekyLowerHook-${mode} COMMAND CheekyUEVRTests --lower-${mode})
    endforeach()
    add_test(NAME CheekyRrContract COMMAND CheekyTests --rr-contract)
    add_test(NAME CheekyHigherHook-rr-streamline COMMAND CheekyUEVRTests --lower-dx12-rr-streamline --higher-hook)
    foreach(mode dx12-rr dx12-rr-c dx12-rr-ota dx12-rr-streamline dx12-rr-streamline-c dx12-rr-ota-streamline)
        add_test(NAME CheekyRealVR-${mode} COMMAND CheekyUEVRTests --realvr-${mode})
    endforeach()

endif()

if(CHEEKY_BUILD_STANDALONE)
    include(cmake/Standalone.cmake)
endif()
