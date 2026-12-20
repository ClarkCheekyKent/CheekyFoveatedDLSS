if(NOT MSVC)
    message(FATAL_ERROR "Standalone DXGI forwarding requires MSVC x64 MASM")
endif()
enable_language(ASM_MASM)
set(CHEEKY_IMGUI third_party/imgui)
add_library(CheekyFoveatedDLSSHost MODULE
    standalone/host.cpp standalone/vulkan_overlay.cpp src/vulkan_api.cpp
    standalone/menu.cpp standalone/menu_canvas.cpp standalone/menu.rc companion/fonts.rc
    ${CHEEKY_IMGUI}/backends/imgui_impl_vulkan.cpp standalone/overlay.cpp standalone/overlay_input.cpp uevr/settings_io.cpp src/settings.cpp src/foveation.cpp
    ${CHEEKY_IMGUI}/imgui.cpp ${CHEEKY_IMGUI}/imgui_draw.cpp
    ${CHEEKY_IMGUI}/imgui_tables.cpp ${CHEEKY_IMGUI}/imgui_widgets.cpp
    ${CHEEKY_IMGUI}/backends/imgui_impl_win32.cpp
    ${CHEEKY_IMGUI}/backends/imgui_impl_dx11.cpp ${CHEEKY_IMGUI}/backends/imgui_impl_dx12.cpp
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c)
target_compile_definitions(CheekyFoveatedDLSSHost PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
target_include_directories(CheekyFoveatedDLSSHost PRIVATE third_party/vulkan/include standalone companion shared src uevr
    ${CHEEKY_IMGUI} ${CHEEKY_IMGUI}/backends third_party/minhook/include)
target_link_libraries(CheekyFoveatedDLSSHost PRIVATE d3d11 d3d12 d3dcompiler dxgi dxguid user32 imm32 dwmapi)
add_dependencies(CheekyFoveatedDLSSHost CheekyFoveatedDLSSRuntime)
add_library(CheekyStandaloneProxy MODULE bootstrap/loader.cpp bootstrap/dxgi_proxy.cpp
    bootstrap/dxgi_exports.asm bootstrap/dxgi.def bootstrap/dxgi.rc)
add_library(CheekyVersionProxy MODULE bootstrap/loader.cpp bootstrap/version_proxy.cpp
    bootstrap/version_exports.asm bootstrap/version.def)
target_include_directories(CheekyStandaloneProxy PRIVATE bootstrap)
target_include_directories(CheekyVersionProxy PRIVATE bootstrap)
add_executable(CheekyOverlayTests tests/overlay_tests.cpp standalone/overlay.cpp standalone/overlay_input.cpp
    tests/menu_tests.cpp standalone/menu.cpp standalone/menu_canvas.cpp standalone/menu.rc companion/fonts.rc
    uevr/settings_io.cpp src/settings.cpp src/foveation.cpp
    ${CHEEKY_IMGUI}/imgui.cpp ${CHEEKY_IMGUI}/imgui_draw.cpp
    ${CHEEKY_IMGUI}/imgui_tables.cpp ${CHEEKY_IMGUI}/imgui_widgets.cpp
    ${CHEEKY_IMGUI}/backends/imgui_impl_win32.cpp
    ${CHEEKY_IMGUI}/backends/imgui_impl_dx11.cpp ${CHEEKY_IMGUI}/backends/imgui_impl_dx12.cpp)
target_sources(CheekyOverlayTests PRIVATE
    tests/vulkan_overlay_tests.cpp standalone/vulkan_overlay.cpp src/vulkan_api.cpp
    ${CHEEKY_IMGUI}/backends/imgui_impl_vulkan.cpp
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c)
target_include_directories(CheekyOverlayTests PRIVATE standalone companion shared src uevr ${CHEEKY_IMGUI} ${CHEEKY_IMGUI}/backends
    third_party/minhook/include third_party/vulkan/include)
target_link_libraries(CheekyOverlayTests PRIVATE d3d11 d3d12 d3dcompiler dxgi dxguid user32 imm32 dwmapi)
target_compile_definitions(CheekyOverlayTests PRIVATE CHEEKY_OVERLAY_TEST_DESKTOP IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
add_dependencies(CheekyOverlayTests CheekyOpenXRLayer)
add_test(NAME CheekyOverlay-Menu COMMAND CheekyOverlayTests --menu)
add_test(NAME CheekyOverlay-Input COMMAND CheekyOverlayTests --input)
add_test(NAME CheekyOverlay-Shared11 COMMAND CheekyOverlayTests --shared11)
foreach(target CheekyFoveatedDLSSHost CheekyStandaloneProxy CheekyVersionProxy CheekyOverlayTests)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8>)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF PREFIX ""
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
endforeach()
foreach(api dx11 dx12)
    foreach(color sdr hdr10 scrgb)
        add_test(NAME CheekyOverlay-${api}-${color} COMMAND CheekyOverlayTests --${api} --${color})
        set_tests_properties(CheekyOverlay-${api}-${color} PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
    endforeach()
endforeach()
set_target_properties(CheekyFoveatedDLSSHost PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/CheekyFoveatedDLSS"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/CheekyFoveatedDLSS")
# Keep proxy DLLs away from test executables: otherwise the Windows loader
# would inject Cheeky into every native regression test before main().
set_target_properties(CheekyVersionProxy PROPERTIES OUTPUT_NAME version
    ARCHIVE_OUTPUT_NAME CheekyVersionProxy PDB_NAME CheekyVersionProxy
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/version-loader"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/version-loader")
set_target_properties(CheekyStandaloneProxy PROPERTIES OUTPUT_NAME dxgi
    ARCHIVE_OUTPUT_NAME CheekyStandaloneProxy PDB_NAME CheekyStandaloneProxy
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/standalone-loader"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/standalone-loader")

add_executable(CheekyRuntimeHostTests tests/runtime_host_tests.cpp)
target_include_directories(CheekyRuntimeHostTests PRIVATE src shared uevr)
target_link_libraries(CheekyRuntimeHostTests PRIVATE d3d11 d3d12 dxgi)
add_dependencies(CheekyRuntimeHostTests CheekyFoveatedDLSSRuntime)
add_executable(CheekyBootstrapTests bootstrap/tests.cpp)
add_library(CheekyBootstrapFakeHost MODULE bootstrap/fake_host.cpp)
add_library(CheekyFakeCore MODULE tests/fake_ngx_core.cpp tests/fake_ngx_core.rc)
add_library(CheekyFakeCoreProxy MODULE tests/fake_ngx_core.cpp tests/fake_ngx_core.rc)
target_compile_definitions(CheekyFakeCoreProxy PRIVATE CHEEKY_FAKE_CORE_PROXY)
add_executable(CheekyCoreDiscoveryTests tests/core_discovery_tests.cpp)
target_include_directories(CheekyCoreDiscoveryTests PRIVATE shared src tests)
foreach(target CheekyRuntimeHostTests CheekyBootstrapTests CheekyBootstrapFakeHost CheekyFakeCore CheekyFakeCoreProxy CheekyCoreDiscoveryTests)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF PREFIX ""
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
endforeach()
foreach(target CheekyFakeCore CheekyFakeCoreProxy)
    target_include_directories(${target} PRIVATE src)
    target_link_options(${target} PRIVATE /OPT:NOICF)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures")
endforeach()
add_dependencies(CheekyCoreDiscoveryTests CheekyFoveatedDLSSRuntime CheekyFakeCore CheekyFakeCoreProxy)
foreach(mode accept reject)
    add_test(NAME CheekyCoreDiscovery-${mode} COMMAND CheekyCoreDiscoveryTests ${mode}
        $<TARGET_FILE:CheekyFoveatedDLSSRuntime> $<TARGET_FILE:CheekyFakeCore> $<TARGET_FILE:CheekyFakeCoreProxy>)
endforeach()
if(TARGET CheekyFakeNGX)
    add_dependencies(CheekyCoreDiscoveryTests CheekyFakeNGX)
    foreach(api dx11 dx12 vulkan)
        add_test(NAME CheekyOtaDiscovery-${api} COMMAND CheekyCoreDiscoveryTests ${api}-ota
            $<TARGET_FILE:CheekyFoveatedDLSSRuntime> $<TARGET_FILE:CheekyFakeNGX> unused)
    endforeach()
endif()
add_dependencies(CheekyBootstrapTests CheekyStandaloneProxy CheekyVersionProxy CheekyBootstrapFakeHost)
foreach(mode proxy missing chain broken-chain loop-chain device-chain)
    add_test(NAME CheekyBootstrap-${mode} COMMAND CheekyBootstrapTests ${mode}
        $<TARGET_FILE:CheekyStandaloneProxy> $<TARGET_FILE:CheekyBootstrapFakeHost>)
endforeach()
foreach(mode version version-local-dxgi)
    add_test(NAME CheekyBootstrap-${mode} COMMAND CheekyBootstrapTests ${mode}
        $<TARGET_FILE:CheekyVersionProxy> $<TARGET_FILE:CheekyBootstrapFakeHost>)
endforeach()
add_test(NAME CheekyRuntimeStandalone-DX12 COMMAND CheekyRuntimeHostTests)
add_test(NAME CheekyRuntimeStandalone-DX11 COMMAND CheekyRuntimeHostTests --dx11)
add_test(NAME CheekyRuntimeOwnership COMMAND CheekyRuntimeHostTests --conflict)
# LibOVR runtime and Pimax PVR client fixtures, named as the game loads them.
add_library(CheekyFakeLibOVR MODULE tests/fake_libovr.cpp)
add_library(CheekyFakePVR MODULE tests/fake_pvr.cpp)
foreach(fixture CheekyFakeLibOVR CheekyFakePVR)
    target_compile_features(${fixture} PRIVATE cxx_std_20)
    target_compile_definitions(${fixture} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_options(${fixture} PRIVATE /OPT:NOICF)
    set_target_properties(${fixture} PROPERTIES PREFIX "" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/test-fixtures")
endforeach()
set_target_properties(CheekyFakeLibOVR PROPERTIES OUTPUT_NAME "LibOVRRT64_1")
set_target_properties(CheekyFakePVR PROPERTIES OUTPUT_NAME "LibPVRClient64")
add_dependencies(CheekyRuntimeHostTests CheekyFakeLibOVR CheekyFakePVR)
foreach(mode libovr libovr-legacy libovr-late libovr-borrowed libovr-copied-table)
    add_test(NAME CheekyRuntimeStandalone-${mode} COMMAND CheekyRuntimeHostTests --${mode})
endforeach()

if(CHEEKY_BUILD_UEVR)
    add_test(NAME CheekyRuntimeTransport-Ota COMMAND CheekyRuntimeHostTests --transport-ota)
    add_test(NAME CheekyRuntimeTransport-OtaOnly COMMAND CheekyRuntimeHostTests --transport-ota-only)
    add_dependencies(CheekyRuntimeHostTests CheekyFakeNGX CheekyFakeOpenVR)
    add_test(NAME CheekyRuntimeUEVR-Transport COMMAND CheekyRuntimeHostTests --uevr --transport)
    add_test(NAME CheekyRuntimeStandalone-Transport COMMAND CheekyRuntimeHostTests --transport)
    add_test(NAME CheekyRuntimeStandalone-TransportInitFailure COMMAND CheekyRuntimeHostTests --transport-init-failure)
    foreach(abi 022 027 028 029)
        add_test(NAME CheekyRuntimeStandalone-OpenVR-${abi} COMMAND CheekyRuntimeHostTests --openvr-late-${abi})
    endforeach()
    add_executable(CheekyStandaloneHostTests tests/standalone_host_tests.cpp tests/late_attach_tests.cpp
        tests/layer_host_tests.cpp tests/companion_tests.cpp uevr/settings_io.cpp src/settings.cpp src/foveation.cpp)
    target_compile_features(CheekyStandaloneHostTests PRIVATE cxx_std_20)
    target_compile_definitions(CheekyStandaloneHostTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_include_directories(CheekyStandaloneHostTests PRIVATE standalone src shared uevr)
    target_link_libraries(CheekyStandaloneHostTests PRIVATE d3d11 d3d12 dxgi d3dcompiler dxguid)
    set_target_properties(CheekyStandaloneHostTests PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    add_dependencies(CheekyStandaloneHostTests CheekyFoveatedDLSSHost CheekyFakeNGX CheekyFakeStreamline
        CheekyFakeRealVR CheekyOpenXRLayer CheekyCtl CheekyStandaloneProxy CheekyVersionProxy)
    add_test(NAME CheekyNativeVrProxy COMMAND CheekyStandaloneHostTests native-vr)
    foreach(mode native native-c streamline missing-lower public-first public-first-c ota ota-c ota-streamline ota-ambiguous dx12-rr dx12-rr-c dx12-rr-ota dx12-rr-streamline dx12-rr-streamline-c dx12-rr-ota-streamline)
        add_test(NAME CheekyStandaloneRealVR-${mode} COMMAND CheekyStandaloneHostTests realvr-${mode})
    endforeach()
    foreach(mode dx11 dx11-c dx12 dx12-c streamline streamline-dx11 fg fg-dx11)
        add_test(NAME CheekyHost-standalone-${mode} COMMAND CheekyStandaloneHostTests ${mode})
    endforeach()
    foreach(api dx11 dx12)
        foreach(attachment early late)
            add_test(NAME CheekySoftwareDiscovery-${api}-${attachment}
                COMMAND CheekyStandaloneHostTests startup-${api}-${attachment})
        endforeach()
    endforeach()
endif()

add_library(CheekyVulkanLayer MODULE vulkan_layer/bootstrap.cpp)
target_compile_features(CheekyVulkanLayer PRIVATE cxx_std_20)
target_compile_definitions(CheekyVulkanLayer PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
set_target_properties(CheekyVulkanLayer PROPERTIES PREFIX "" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
