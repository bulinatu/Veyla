cmake_minimum_required(VERSION 3.25)
project(BetterRemotePlay VERSION 3.0.0 LANGUAGES CXX)
# The display/update string for the beta. The numeric project version stays
# 3.0.0 so packaging and the delta keep the usual shape.
set(BRP_APP_VERSION_STRING "3.0.0-beta23")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT WIN32)
    message(FATAL_ERROR "BetterRemotePlay is Windows-first; port the presenter before other platforms.")
endif()

# --- NVIDIA NGX / DLSS SDK headers -----------------------------------------
# DLSS SR, DLAA and DLSS Frame Generation are compiled into brp_media. NVIDIA's
# NGX headers are proprietary and are not redistributed by this repository.
# Point NGX_SDK_INC at the include directory of the pinned DLSS SDK
# (NVIDIA/DLSS v310.9.16, NGX API 1.5.0). The legacy in-tree path is accepted
# while the headers are still tracked; set NGX_SDK_INC for a clean/release
# build.
set(NGX_SDK_INC "" CACHE PATH "NVIDIA NGX/DLSS SDK include directory (contains nvsdk_ngx.h)")
if(NGX_SDK_INC)
    set(BRP_NGX_INCLUDE "${NGX_SDK_INC}")
elseif(EXISTS "${CMAKE_SOURCE_DIR}/third_party/nvidia-ngx/include/nvsdk_ngx.h")
    set(BRP_NGX_INCLUDE "${CMAKE_SOURCE_DIR}/third_party/nvidia-ngx/include")
    message(WARNING
        "Using the tracked NVIDIA NGX headers. They are proprietary and must "
        "not be redistributed; set -DNGX_SDK_INC=<DLSS-SDK>/include for a "
        "release build.")
else()
    set(BRP_NGX_INCLUDE "")
endif()
if(BRP_NGX_INCLUDE)
    get_filename_component(BRP_NGX_INCLUDE "${BRP_NGX_INCLUDE}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
endif()
if(NOT EXISTS "${BRP_NGX_INCLUDE}/nvsdk_ngx.h")
    message(FATAL_ERROR
        "NVIDIA NGX/DLSS SDK headers were not found.\n"
        "Set -DNGX_SDK_INC=<path-to-DLSS-SDK>/include (NGX API 1.5.0, "
        "DLSS SDK 310.9.16). The headers are proprietary and are not "
        "redistributed by this repository. See docs/build-reproducibility.md.")
endif()
message(STATUS "NVIDIA NGX headers: ${BRP_NGX_INCLUDE}")

add_library(brp_media STATIC
    src/platform/win32_window.cpp
    src/media/pipeline.cpp
    src/media/dx12_video.cpp
    src/media/amd_fsr.cpp
    src/media/amd_fsr_fg.cpp
    src/media/nv_dlss_fg.cpp
    src/media/fg_proxy.cpp
    src/media/ai_runtime.cpp
src/media/ngx_state.cpp
    src/media/nv_of.cpp
    src/media/nv_vfx.cpp
    src/media/nv_dlss_sr.cpp
    src/media/nv_dlssnr.cpp
    src/media/nr_async.cpp
    src/media/ai_worker_client.cpp
    src/media/nv_reflex.cpp
    src/media/rgba_scale.cpp
)
target_include_directories(brp_media PUBLIC src)
target_include_directories(brp_media PUBLIC third_party/nvidia-of)
target_include_directories(brp_media PRIVATE
    third_party/agility-sdk/include
    third_party/amd-fsr/api/include
    third_party/amd-fsr/upscalers/include
    third_party/amd-fsr/framegeneration/include
    "${BRP_NGX_INCLUDE}")
target_compile_definitions(brp_media PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
target_link_libraries(brp_media PUBLIC d3d11 dxgi d3dcompiler d3d12 dwmapi shell32 version bcrypt)

if (MSVC)
    target_compile_options(brp_media PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(brp-bench tools/brp-bench/main.cpp)
target_link_libraries(brp-bench PRIVATE brp_media)

add_executable(dx12_video_probe tools/dx12_video_probe/main.cpp)
target_link_libraries(dx12_video_probe PRIVATE brp_media)
add_executable(nvof_probe tools/nvof_probe/main.cpp)
target_link_libraries(nvof_probe PRIVATE brp_media)

# Disposable AI worker: one process per Remote Play session. It owns the
# NVIDIA/AMD enhancement runtimes and returns duplicated shared D3D12 handles.
add_executable(veyla-ai-worker tools/ai_worker/main.cpp)
target_link_libraries(veyla-ai-worker PRIVATE brp_media winmm)
set_target_properties(veyla-ai-worker PROPERTIES OUTPUT_NAME "veyla-ai-worker")
if (MSVC)
    target_compile_options(veyla-ai-worker PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(ai_worker_probe tools/ai_worker_probe/main.cpp)
target_link_libraries(ai_worker_probe PRIVATE brp_media)
if (MSVC)
    target_compile_options(ai_worker_probe PRIVATE /W4 /permissive- /utf-8)
endif()

# Deterministic AI runtime/IPC tests. No GPU or NGX initialization.
add_executable(ai_pipeline_tests tools/ai_pipeline_tests/main.cpp)
target_link_libraries(ai_pipeline_tests PRIVATE brp_media)
if (MSVC)
    target_compile_options(ai_pipeline_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(system_info_probe tools/system_info_probe/main.cpp
    src/next/platform/system_info.cpp)
target_include_directories(system_info_probe PRIVATE src/next src)
target_link_libraries(system_info_probe PRIVATE brp_media)
if (MSVC)
    target_compile_options(system_info_probe PRIVATE /W4 /permissive- /utf-8)
endif()
target_compile_options(dx12_video_probe PRIVATE /Zi)
target_link_options(dx12_video_probe PRIVATE /DEBUG)

add_executable(dx12_dlss_probe tools/dx12_dlss_probe/main.cpp)
target_link_libraries(dx12_dlss_probe PRIVATE brp_media)
target_include_directories(dx12_dlss_probe PRIVATE "${BRP_NGX_INCLUDE}")
target_compile_options(dx12_dlss_probe PRIVATE /Zi)
target_link_options(dx12_dlss_probe PRIVATE /DEBUG)

add_executable(dx12_fsr_probe tools/dx12_fsr_probe/main.cpp)
target_link_libraries(dx12_fsr_probe PRIVATE brp_media)
target_compile_options(dx12_fsr_probe PRIVATE /Zi)
target_link_options(dx12_fsr_probe PRIVATE /DEBUG)

add_executable(dlssg_native_probe tools/dlssg_native_probe/main.cpp)
target_link_libraries(dlssg_native_probe PRIVATE brp_media winmm)
target_compile_options(dlssg_native_probe PRIVATE /Zi)
target_link_options(dlssg_native_probe PRIVATE /DEBUG)

if (MSVC)
    target_compile_options(brp-bench PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(vfx_probe tools/vfx_probe/main.cpp)
target_link_libraries(vfx_probe PRIVATE brp_media)
target_compile_options(vfx_probe PRIVATE /Zi)
target_link_options(vfx_probe PRIVATE /DEBUG)

add_executable(vfg_pace_probe tools/vfg_pace_probe/main.cpp)
target_link_libraries(vfg_pace_probe PRIVATE brp_media)
target_compile_options(vfg_pace_probe PRIVATE /Zi)
target_link_options(vfg_pace_probe PRIVATE /DEBUG)

add_executable(dlss_sr_module_probe tools/dlss_sr_module_probe/main.cpp)
target_link_libraries(dlss_sr_module_probe PRIVATE brp_media)

add_executable(nr_module_probe tools/nr_module_probe/main.cpp)
target_link_libraries(nr_module_probe PRIVATE brp_media)

add_executable(nr_motion_probe tools/nr_motion_probe/main.cpp)
target_link_libraries(nr_motion_probe PRIVATE brp_media)

add_executable(nr_sr_chain_probe tools/nr_sr_chain_probe/main.cpp)
target_link_libraries(nr_sr_chain_probe PRIVATE brp_media)

add_executable(nr_fg_probe tools/nr_fg_probe/main.cpp)
target_link_libraries(nr_fg_probe PRIVATE brp_media)
target_compile_options(dlss_sr_module_probe PRIVATE /Zi)
target_link_options(dlss_sr_module_probe PRIVATE /DEBUG)


# Diagnostic only: DLSSNR signed-snippet host probes. They are built only when
# NGX_SDK_INC is explicitly supplied, not for the legacy in-tree header path.
if(NGX_SDK_INC)
    add_executable(dlssnr_probe tools/dlssnr_probe/main.cpp)
    target_include_directories(dlssnr_probe PRIVATE "${BRP_NGX_INCLUDE}")
    target_link_libraries(dlssnr_probe PRIVATE d3d11 d3d12 dxgi)
    target_compile_options(dlssnr_probe PRIVATE /Zi)
    target_link_options(dlssnr_probe PRIVATE /DEBUG)

    add_executable(dlss_sr_probe tools/dlss_sr_probe/main.cpp)
    target_include_directories(dlss_sr_probe PRIVATE "${BRP_NGX_INCLUDE}")
    target_link_libraries(dlss_sr_probe PRIVATE d3d11 dxgi)
    target_compile_options(dlss_sr_probe PRIVATE /Zi)
    target_link_options(dlss_sr_probe PRIVATE /DEBUG)

    add_executable(dlss_sr_d3d12_probe tools/dlss_sr_d3d12_probe/main.cpp)
    target_include_directories(dlss_sr_d3d12_probe PRIVATE "${BRP_NGX_INCLUDE}")
    target_link_libraries(dlss_sr_d3d12_probe PRIVATE d3d11 d3d12 dxgi)
    target_compile_options(dlss_sr_d3d12_probe PRIVATE /Zi)
    target_link_options(dlss_sr_d3d12_probe PRIVATE /DEBUG)
endif()

# --- Application shell (Direct2D UI over the same D3D11 device) -------------

add_library(brp_ui STATIC
    src/ui/ui_renderer.cpp
)
target_include_directories(brp_ui PUBLIC src)
target_link_libraries(brp_ui PUBLIC brp_media d2d1 dwrite)

# Diagnostic only: isolates D2D/D3D11 interop problems from app code.
add_executable(d2d_probe tools/d2d_probe/main.cpp)
target_link_libraries(d2d_probe PRIVATE d2d1 d3d11 dxgi)

if (MSVC)
    target_compile_options(brp_ui PRIVATE /W4 /permissive- /utf-8)
endif()

# --- Session layer: chiaki-ng registration subset -------------------------
# Only the PIN/PSN registration path, no decoder and no protobuf. mbedTLS is
# fetched and built as a static dependency (chiaki-ng's Windows configuration).
include(FetchContent)
# mbedTLS 2.28 declares cmake_minimum_required(3.1); CMake 4 rejects it.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
FetchContent_Declare(mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG f2f9399769ac5dafb75d9da7f6895b7b0da50efd  # v2.28.10, last 2.28 LTS
    GIT_PROGRESS TRUE)
FetchContent_MakeAvailable(mbedtls)

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/chiaki-gen/chiaki")
file(WRITE "${CMAKE_BINARY_DIR}/chiaki-gen/chiaki/config.h"
"#pragma once
#define CHIAKI_LIB_ENABLE_OPUS 0
#define CHIAKI_LIB_ENABLE_PI_DECODER 0
#define CHIAKI_LIB_ENABLE_FFMPEG_DECODER 0
")

set(CHIAKI_ROOT "${CMAKE_SOURCE_DIR}/vendor/chiaki-ng")
foreach(_chiaki_dep
        lib/src/session.c
        third-party/nanopb/pb.h
        third-party/jerasure/include/jerasure.h
        third-party/gf-complete/include/gf_complete.h)
    if(NOT EXISTS "${CHIAKI_ROOT}/${_chiaki_dep}")
        message(FATAL_ERROR
            "chiaki-ng is not initialized: missing ${CHIAKI_ROOT}/${_chiaki_dep}.\n"
            "Run: git submodule update --init --depth 1\n"
            "Then: git -C vendor/chiaki-ng submodule update --init --depth 1 "
            "third-party/nanopb third-party/jerasure third-party/gf-complete")
    endif()
endforeach()

# The transport core is a submodule; our changes to it are tracked as a patch
# so a clean checkout + `git submodule update` can reproduce the exact binary.
# The patch is applied at configure time only when it is not already present.
set(BRP_CHIAKI_PATCH "${CMAKE_SOURCE_DIR}/patches/chiaki-ng-veyla-beta20.patch")
if(NOT EXISTS "${BRP_CHIAKI_PATCH}")
    message(FATAL_ERROR
        "Required chiaki-ng patch is missing: ${BRP_CHIAKI_PATCH}")
endif()
if(NOT EXISTS "${CHIAKI_ROOT}/.git")
    message(FATAL_ERROR
        "vendor/chiaki-ng must be a git submodule so the tracked patch can "
        "be applied. Run: git submodule update --init --depth 1")
endif()
if (EXISTS "${CHIAKI_ROOT}/.git")
    execute_process(
        COMMAND git -C "${CHIAKI_ROOT}" apply --reverse --check "${BRP_CHIAKI_PATCH}"
        RESULT_VARIABLE BRP_CHIAKI_PATCH_ALREADY
        OUTPUT_QUIET ERROR_QUIET)
    if (NOT BRP_CHIAKI_PATCH_ALREADY EQUAL 0)
        execute_process(
            COMMAND git -C "${CHIAKI_ROOT}" apply --check "${BRP_CHIAKI_PATCH}"
            RESULT_VARIABLE BRP_CHIAKI_PATCH_CHECK
            OUTPUT_QUIET ERROR_QUIET)
        if (BRP_CHIAKI_PATCH_CHECK EQUAL 0)
            execute_process(
                COMMAND git -C "${CHIAKI_ROOT}" apply "${BRP_CHIAKI_PATCH}"
                RESULT_VARIABLE BRP_CHIAKI_PATCH_APPLY)
            if (NOT BRP_CHIAKI_PATCH_APPLY EQUAL 0)
                message(FATAL_ERROR "Failed to apply ${BRP_CHIAKI_PATCH}")
            endif()
            message(STATUS "Applied tracked chiaki-ng patch")
        else()
            message(FATAL_ERROR
                "vendor/chiaki-ng has local changes that do not match "
                "${BRP_CHIAKI_PATCH}. Reset the submodule to commit "
                "43728af2e639fecb8a7af1cd68c29820a40de973 and reconfigure.")
        endif()
    endif()
endif()

foreach(_takion_file takion.pb.c takion.pb.h)
    if(NOT EXISTS "${CMAKE_SOURCE_DIR}/generated/takion/${_takion_file}")
        message(FATAL_ERROR
            "generated/takion/${_takion_file} is missing. Restore the "
            "checked-in generated Takion sources; see "
            "generated/takion/README.md.")
    endif()
endforeach()

add_library(brp_session STATIC
    ${CHIAKI_ROOT}/lib/src/common.c
    ${CHIAKI_ROOT}/lib/src/base64.c
    ${CHIAKI_ROOT}/lib/src/log.c
    ${CHIAKI_ROOT}/lib/src/thread.c
    ${CHIAKI_ROOT}/lib/src/time.c
    ${CHIAKI_ROOT}/lib/src/random.c
    ${CHIAKI_ROOT}/lib/src/sock.c
    ${CHIAKI_ROOT}/lib/src/http.c
    ${CHIAKI_ROOT}/lib/src/rpcrypt.c
    ${CHIAKI_ROOT}/lib/src/ecdh.c
    ${CHIAKI_ROOT}/lib/src/regist.c
    ${CHIAKI_ROOT}/lib/src/stoppipe.c
    ${CHIAKI_ROOT}/lib/src/remote/rudp.c
    ${CHIAKI_ROOT}/lib/src/remote/rudpsendbuffer.c
    ${CHIAKI_ROOT}/lib/src/session.c
    ${CHIAKI_ROOT}/lib/src/takion.c
    ${CHIAKI_ROOT}/lib/src/ctrl.c
    ${CHIAKI_ROOT}/lib/src/streamconnection.c
    ${CHIAKI_ROOT}/lib/src/videoreceiver.c
    ${CHIAKI_ROOT}/lib/src/audioreceiver.c
    ${CHIAKI_ROOT}/lib/src/frameprocessor.c
    ${CHIAKI_ROOT}/lib/src/reorderqueue.c
    ${CHIAKI_ROOT}/lib/src/congestioncontrol.c
    ${CHIAKI_ROOT}/lib/src/takionsendbuffer.c
    ${CHIAKI_ROOT}/lib/src/packetstats.c
    ${CHIAKI_ROOT}/lib/src/audio.c
    ${CHIAKI_ROOT}/lib/src/bitstream.c
    ${CHIAKI_ROOT}/lib/src/gkcrypt.c
    ${CHIAKI_ROOT}/lib/src/senkusha.c
    ${CHIAKI_ROOT}/lib/src/launchspec.c
    ${CHIAKI_ROOT}/lib/src/discovery.c
    ${CHIAKI_ROOT}/lib/src/discoveryservice.c
    ${CMAKE_SOURCE_DIR}/generated/takion/takion.pb.c
    ${CHIAKI_ROOT}/lib/src/feedback.c
    ${CHIAKI_ROOT}/lib/src/feedbacksender.c
    ${CHIAKI_ROOT}/lib/src/controller.c
    ${CHIAKI_ROOT}/lib/src/orientation.c
    ${CHIAKI_ROOT}/third-party/nanopb/pb_encode.c
    ${CHIAKI_ROOT}/third-party/nanopb/pb_decode.c
    ${CHIAKI_ROOT}/third-party/nanopb/pb_common.c    src/session/rp_strings.c
    src/session/aia_stub.c
    src/session/pairing.cpp
)
target_include_directories(brp_session PUBLIC
    "${CMAKE_SOURCE_DIR}/src/session/shim"
    "${CHIAKI_ROOT}/lib/include"
    "${CHIAKI_ROOT}/lib/src"
    "${CMAKE_BINARY_DIR}/chiaki-gen"
    "${CMAKE_SOURCE_DIR}/generated/takion"
    src
)
target_compile_definitions(brp_session PUBLIC CHIAKI_LIB_ENABLE_MBEDTLS)
target_link_libraries(brp_session PUBLIC mbedtls mbedx509 mbedcrypto ws2_32 bcrypt)
set_target_properties(brp_session PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)

target_compile_options(brp_session PRIVATE $<$<COMPILE_LANGUAGE:C>:/Zi>)

add_executable(discover_probe tools/discover_probe/main.cpp src/session/discovery.cpp)
target_include_directories(discover_probe PRIVATE src)
target_link_libraries(discover_probe PRIVATE brp_session)

add_executable(pair_probe tools/pair_probe/main.cpp src/session/profile.cpp)
target_link_libraries(pair_probe PRIVATE brp_session)
target_compile_options(pair_probe PRIVATE /Zi)
target_link_options(pair_probe PRIVATE /DEBUG)

add_executable(wake_probe tools/wake_probe/main.cpp src/session/profile.cpp
    src/session/discovery.cpp)
target_include_directories(wake_probe PRIVATE src)
target_link_libraries(wake_probe PRIVATE brp_session)

# The real client will link the forked chiaki-ng session layer.
# vendor/chiaki-ng/lib/src is the transport/protocol core (session, ctrl, takion,
# fec, videoreceiver, audioreceiver, controller, discovery, regist, ...).
# setsu is the extracted protocol library. Both are vendored now so the tree is
# stable; the target that compiles them lands in Phase 2.
file(GLOB CHIAKI_CORE CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/vendor/chiaki-ng/lib/src/*.c")
file(GLOB SETSU_CORE CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/vendor/chiaki-ng/setsu/src/*.c")
if (CHIAKI_CORE)
    list(LENGTH CHIAKI_CORE chiaki_count)
    message(STATUS "chiaki-ng core vendored: ${chiaki_count} C sources -> brp-session (Phase 2)")
else()
    message(STATUS "chiaki-ng submodule not populated (git submodule update --init --depth 1)")
endif()

# --- Decode path (libavcodec) ---------------------------------------------
# The FFmpeg shared SDK is external and gitignored. It must be provisioned
# explicitly; never fall back to a system installation or PATH.
set(FFMPEG_ROOT "${CMAKE_SOURCE_DIR}/third_party/ffmpeg" CACHE PATH "FFmpeg shared SDK root (include/, lib/, bin/)")
if(NOT FFMPEG_ROOT)
    set(FFMPEG_ROOT "${CMAKE_SOURCE_DIR}/third_party/ffmpeg")
endif()
get_filename_component(FFMPEG_ROOT "${FFMPEG_ROOT}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
foreach(_ffmpeg_file
        include/libavcodec/avcodec.h
        include/libavformat/avformat.h
        include/libavutil/avutil.h
        include/libavutil/hwcontext_d3d11va.h
        include/libswscale/swscale.h
        include/libswresample/swresample.h
        lib/avcodec.lib
        lib/avformat.lib
        lib/avutil.lib
        lib/swscale.lib
        lib/swresample.lib
        bin/avcodec-63.dll
        bin/avformat-63.dll
        bin/avutil-61.dll
        bin/swscale-10.dll
        bin/swresample-7.dll)
    if(NOT EXISTS "${FFMPEG_ROOT}/${_ffmpeg_file}")
        message(FATAL_ERROR
            "FFmpeg shared SDK is missing ${FFMPEG_ROOT}/${_ffmpeg_file}.\n"
            "Provision the pinned FFmpeg 9.1 shared SDK, or pass "
            "-DFFMPEG_ROOT=<path>. See docs/build-reproducibility.md. "
            "Do not use a system/global FFmpeg.")
    endif()
endforeach()
message(STATUS "FFmpeg SDK: ${FFMPEG_ROOT}")

# Small GPU-side content sampler shared by the decoder and its tests. It has no
# FFmpeg dependency: only D3D11 and the runtime shader compiler.
add_library(brp_frame_content STATIC src/media/gpu_frame_sampler.cpp)
target_include_directories(brp_frame_content PUBLIC src)
target_link_libraries(brp_frame_content PUBLIC d3d11 d3dcompiler)
target_compile_definitions(brp_frame_content PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
if (MSVC)
    target_compile_options(brp_frame_content PRIVATE /W4 /permissive- /utf-8)
endif()

add_library(brp_decode STATIC src/media/decoder.cpp)
target_include_directories(brp_decode PUBLIC src "${FFMPEG_ROOT}/include")
target_link_libraries(brp_decode PUBLIC
    brp_frame_content
    "${FFMPEG_ROOT}/lib/avcodec.lib"
    "${FFMPEG_ROOT}/lib/avformat.lib"
    "${FFMPEG_ROOT}/lib/avutil.lib"
    "${FFMPEG_ROOT}/lib/swscale.lib"
    "${FFMPEG_ROOT}/lib/swresample.lib"
    d3d11)
add_executable(frame_content_tests tools/frame_content_tests/main.cpp)
target_link_libraries(frame_content_tests PRIVATE brp_frame_content)
if (MSVC)
    target_compile_options(frame_content_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(frame_telemetry_tests tools/frame_telemetry_tests/main.cpp)
target_include_directories(frame_telemetry_tests PRIVATE src)
if (MSVC)
    target_compile_options(frame_telemetry_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(decode_probe tools/decode_probe/main.cpp)
target_link_libraries(decode_probe PRIVATE brp_decode)
add_executable(scale_probe tools/scale_probe/main.cpp)
target_link_libraries(scale_probe PRIVATE brp_decode)
add_executable(mv_dump tools/mv_dump/main.cpp)
target_link_libraries(mv_dump PRIVATE brp_decode)
add_custom_command(TARGET decode_probe POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${FFMPEG_ROOT}/bin" "$<TARGET_FILE_DIR:decode_probe>")
add_custom_command(TARGET mv_dump POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${FFMPEG_ROOT}/bin" "$<TARGET_FILE_DIR:mv_dump>")

# --- chiaki streaming dependencies (nanopb runtime, jerasure, gf-complete) ---
target_include_directories(brp_session PUBLIC
    "${CHIAKI_ROOT}/third-party/nanopb"
    "${CHIAKI_ROOT}/third-party/jerasure/include"
    "${CHIAKI_ROOT}/third-party/jerasure/src"
    "${CHIAKI_ROOT}/third-party/gf-complete/include"
    "${CHIAKI_ROOT}/third-party/gf-complete/src")
file(GLOB BRP_GF_SRC "${CHIAKI_ROOT}/third-party/gf-complete/src/*.c")
file(GLOB BRP_JER_SRC "${CHIAKI_ROOT}/third-party/jerasure/src/*.c")
target_sources(brp_session PRIVATE ${BRP_GF_SRC} ${BRP_JER_SRC})
target_sources(brp_session PRIVATE "${CMAKE_SOURCE_DIR}/src/session/holepunch_stub.c")
target_sources(brp_session PRIVATE "${CHIAKI_ROOT}/lib/src/fec.c")

# --- BetterRemotePlay Next foundation ---------------------------------------
# Independent of the graphical launcher. No Windows headers in core.
add_library(brp_next_core STATIC
    src/next/config/flat_json.cpp
    src/next/config/settings.cpp
    src/next/config/profiles.cpp
    src/next/diagnostics/log.cpp
    src/next/diagnostics/metrics.cpp
    src/next/app/navigation.cpp
    src/next/app/app_host.cpp
    src/next/app/runtime_settings.cpp
    src/next/update/update_service.cpp
    src/next/ui/theme.cpp
)
target_include_directories(brp_next_core PUBLIC src/next)
target_link_libraries(brp_next_core PUBLIC bcrypt)
    target_compile_definitions(brp_next_core PRIVATE BRP_APP_VERSION="${BRP_APP_VERSION_STRING}")
target_compile_definitions(brp_next_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
# Test-only staging hook. Leave empty for every release build; when set, the
# update service accepts only a loopback HTTP API base (for local E2E tests).
set(BRP_UPDATE_TEST_API_BASE "" CACHE STRING "Loopback GitHub API base for update tests")
if (BRP_UPDATE_TEST_API_BASE)
    target_compile_definitions(brp_next_core PRIVATE "BRP_UPDATE_TEST_API_BASE=\"${BRP_UPDATE_TEST_API_BASE}\"")
endif()
if (MSVC)
    target_compile_options(brp_next_core PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(brp_next_tests src/next/tests/main.cpp)
target_link_libraries(brp_next_tests PRIVATE brp_next_core)

# Diagnostic: verifies the signed setup metadata used by the in-app updater.
add_executable(update_verify_probe tools/update_verify_probe/main.cpp)
target_link_libraries(update_verify_probe PRIVATE brp_next_core winhttp)
if (MSVC)
    target_compile_options(brp_next_tests PRIVATE /W4 /permissive- /utf-8)
endif()

# --- BetterRemotePlay Next streaming service (Stage 4) -----------------------
add_library(brp_next_streaming STATIC
    src/next/streaming/streaming_service.cpp
    src/session/streaming.cpp
    src/session/profile.cpp
    src/session/discovery.cpp
    src/session/psn_auth.cpp
    src/audio/audio_engine.cpp
    src/platform/gamepad.cpp
)
target_include_directories(brp_next_streaming PUBLIC src src/next)
target_link_libraries(brp_next_streaming PUBLIC
    brp_next_core brp_session brp_decode
    hid setupapi xinput ole32 avrt uuid ws2_32 winhttp bcrypt winmm)
if (MSVC)
    target_compile_options(brp_next_streaming PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(brp_next_streaming_tests
    src/next/tests/streaming_service_tests.cpp
)
target_link_libraries(brp_next_streaming_tests PRIVATE brp_next_streaming)
if (MSVC)
    target_compile_options(brp_next_streaming_tests PRIVATE /W4 /permissive- /utf-8)
endif()

# --- BetterRemotePlay Next shell (Stage 3) -----------------------------------
set(BRP_APP_ICON "${CMAKE_SOURCE_DIR}/assets/app.ico")
configure_file(src/next/shell/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)

set(BRP_NEXT_SHELL_SOURCES
    src/next/shell/main_next.cpp
    src/next/shell/next_app.cpp
    src/next/shell/settings_controls.cpp
    src/next/shell/ui_bridge.cpp
    src/next/ai/dlss_fg.cpp
    src/next/ui/widgets.cpp
    src/next/ui/theme.cpp
    src/next/platform/system_info.cpp
    src/next/platform/wifi_info.cpp
    src/next/overlay/overlay_window.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
)
# Headless stream engine driven by the Rust/GPUI shell over the UI bridge.
add_executable(veyla-engine ${BRP_NEXT_SHELL_SOURCES})
target_link_libraries(veyla-engine PRIVATE brp_next_core brp_next_streaming brp_ui brp_media comdlg32 shell32 winmm ws2_32 iphlpapi)
set_target_properties(veyla-engine PROPERTIES OUTPUT_NAME "veyla-engine" WIN32_EXECUTABLE TRUE)
if (MSVC)
    target_compile_options(veyla-engine PRIVATE /W4 /permissive- /utf-8)
endif()
# The engine and its disposable worker need the NGX SR feature next to the
# executable; the Rust launcher and packaging copy the remaining assets.
if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/nvidia-ngx/runtime/nvngx_dlss.dll")
    add_custom_command(TARGET veyla-engine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/third_party/nvidia-ngx/runtime/nvngx_dlss.dll"
            "$<TARGET_FILE_DIR:veyla-engine>/nvngx_dlss.dll")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/assets/fonts/NotoSans-Regular.ttf")
    add_custom_command(TARGET veyla-engine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/assets/fonts"
            "$<TARGET_FILE_DIR:veyla-engine>/fonts")
endif()

