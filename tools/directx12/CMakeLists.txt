cmake_minimum_required(VERSION 3.20)
project(fso_dx12_probe LANGUAGES CXX)

if(NOT WIN32)
	message(FATAL_ERROR "The native D3D12 probe requires a Windows target.")
endif()

add_executable(fso_dx12_probe
	probe.cpp
	lens_pipeline.cpp
	model_probe.cpp
	presentation_probe.cpp
	texture_probe.cpp
	../../code/graphics/directx12/device.cpp
	../../code/graphics/directx12/frame_upload.cpp
	../../code/graphics/directx12/frame_descriptors.cpp
	../../code/graphics/directx12/shader_layout.cpp
	../../code/graphics/directx12/solid_draw.cpp
	../../code/graphics/directx12/texture_upload.cpp
	../../code/graphics/directx12/composition_target.cpp
	../../code/graphics/directx12/scene_targets.cpp
	../../code/graphics/directx12/stock_msaa_resolve.cpp
	../../code/graphics/directx12/shadow_cascades.cpp
	../../code/graphics/directx12/forward_model.cpp
	../../code/graphics/directx12/fullscreen_pass.cpp
	../../code/graphics/directx12/stock_smaa.cpp
)
target_include_directories(fso_dx12_probe PRIVATE ../../code)
target_compile_features(fso_dx12_probe PRIVATE cxx_std_17)
target_compile_definitions(fso_dx12_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(fso_dx12_probe PRIVATE d3d12 dxgi d3dcompiler user32)

# Separate explicit WARP motion diagnostic; not built by the regular smoke job.
add_executable(fso_dx12_motion_probe EXCLUDE_FROM_ALL
	motion_probe.cpp
	../../code/graphics/directx12/device.cpp
	../../code/graphics/directx12/frame_upload.cpp
	../../code/graphics/directx12/frame_descriptors.cpp
	../../code/graphics/directx12/temporal_motion_resolve.cpp)
target_include_directories(fso_dx12_motion_probe PRIVATE ../../code)
target_compile_features(fso_dx12_motion_probe PRIVATE cxx_std_17)
target_compile_definitions(fso_dx12_motion_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(fso_dx12_motion_probe PRIVATE d3d12 dxgi user32)
if(MINGW)
	target_link_options(fso_dx12_motion_probe PRIVATE -municode)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/directx12_shader_pack.cmake")
fso_add_d3d12_shader_pack(fso_dx12_probe "${CMAKE_CURRENT_SOURCE_DIR}/../..")
