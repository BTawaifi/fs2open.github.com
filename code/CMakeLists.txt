
include(util)

INCLUDE(source_groups.cmake)
INCLUDE(voice_rec.cmake)

ADD_LIBRARY(code STATIC ${source_files} ${VOICE_REC_FILES})

target_compile_features(code PUBLIC cxx_std_17)

if(FSO_BUILD_D3D12_DEVELOPMENT)
	target_compile_definitions(code PUBLIC FSO_WITH_D3D12_DEVELOPMENT)
	if(FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION)
		target_compile_definitions(code PRIVATE FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION)
	endif()
	include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/directx12_shader_pack.cmake")
	fso_add_d3d12_shader_pack(code "${CMAKE_CURRENT_SOURCE_DIR}/..")
	include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/directx12_smaa_probe.cmake")
	fso_add_d3d12_private_smaa(code "${CMAKE_CURRENT_SOURCE_DIR}/..")
	include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/directx12_compute_probe.cmake")
	fso_add_d3d12_private_compute(code "${CMAKE_CURRENT_SOURCE_DIR}/..")
	include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/directx12_msaa_probe.cmake")
	fso_add_d3d12_private_msaa(code "${CMAKE_CURRENT_SOURCE_DIR}/..")
	target_sources(code PRIVATE
		graphics/directx12/device.cpp
		graphics/directx12/device.h
		graphics/directx12/frame_upload.cpp
		graphics/directx12/frame_upload.h
		graphics/directx12/frame_descriptors.cpp
		graphics/directx12/frame_descriptors.h
		graphics/directx12/viewport.cpp
		graphics/directx12/viewport.h
		graphics/directx12/solid_draw.cpp
		graphics/directx12/solid_draw.h
		graphics/directx12/texture_upload.cpp
		graphics/directx12/texture_upload.h
		graphics/directx12/composition_target.cpp
		graphics/directx12/composition_target.h
		graphics/directx12/scene_targets.cpp
		graphics/directx12/scene_targets.h
		graphics/directx12/shadow_cascades.cpp
		graphics/directx12/shadow_cascades.h
		graphics/directx12/engine_shadow_caster.cpp
		graphics/directx12/engine_shadow_caster.h
		graphics/directx12/raytracing_geometry.cpp
		graphics/directx12/raytracing_geometry.h
		graphics/directx12/temporal_motion.cpp
		graphics/directx12/temporal_motion.h
		graphics/directx12/temporal_motion_resolve.cpp
		graphics/directx12/temporal_motion_resolve.h
		graphics/directx12/private_compute_pack.cpp
		graphics/directx12/private_compute_pack.h
		graphics/directx12/private_fsr_mission_pack.cpp
		graphics/directx12/private_fsr_mission_pack.h
		graphics/directx12/raytracing_build.cpp
		graphics/directx12/raytracing_build.h
		graphics/directx12/raytracing_scene.cpp
		graphics/directx12/raytracing_scene.h
		graphics/directx12/raytracing_visibility.cpp
		graphics/directx12/raytracing_visibility.h
		graphics/directx12/raytracing_point_visibility.cpp
		graphics/directx12/raytracing_point_visibility.h
		graphics/directx12/stock_msaa_resolve.cpp
		graphics/directx12/stock_msaa_resolve.h
		graphics/directx12/private_msaa_pack.cpp
		graphics/directx12/private_msaa_pack.h
		graphics/directx12/hdr_output_retry.h
		graphics/directx12/engine_directional_ray_shadows.cpp
		graphics/directx12/engine_directional_ray_shadows.h
		graphics/directx12/buffer_store.cpp
		graphics/directx12/buffer_store.h
		graphics/directx12/engine_buffer_hooks.cpp
		graphics/directx12/engine_buffer_hooks.h
		graphics/directx12/geometry.cpp
		graphics/directx12/geometry.h
		graphics/directx12/shader_layout.cpp
		graphics/directx12/shader_layout.h
		graphics/directx12/default_material_pass.cpp
		graphics/directx12/default_material_pass.h
		graphics/directx12/engine_bitmaps.cpp
		graphics/directx12/engine_bitmaps.h
		graphics/directx12/engine_primitives.cpp
		graphics/directx12/engine_primitives.h
		graphics/directx12/forward_model.cpp
		graphics/directx12/forward_model.h
		graphics/directx12/fullscreen_pass.cpp
		graphics/directx12/fullscreen_pass.h
		graphics/directx12/stock_smaa.cpp
		graphics/directx12/stock_smaa.h
		graphics/directx12/smaa_validation_options.h
		graphics/directx12/engine_frame_bridge.cpp
		graphics/directx12/engine_frame_bridge.h
		graphics/directx12/engine_startup.cpp
		graphics/directx12/engine_startup.h
		graphics/directx12/engine_uniforms.cpp
		graphics/directx12/engine_uniforms.h
		graphics/directx12/engine_forward_models.cpp
		graphics/directx12/engine_forward_models.h
		graphics/directx12/engine_model_motion.h
		graphics/directx12/engine_direct_lens.cpp
		graphics/directx12/engine_direct_lens.h
		graphics/directx12/engine_batched_sprites.cpp
		graphics/directx12/engine_batched_sprites.h
		graphics/directx12/engine_rocket_ui.cpp
		graphics/directx12/engine_rocket_ui.h
		graphics/directx12/engine_nanovg.cpp
		graphics/directx12/engine_nanovg.h
		graphics/directx12/engine_movies.cpp
		graphics/directx12/engine_movies.h
		graphics/directx12/engine_shield_impact.cpp
		graphics/directx12/engine_shield_impact.h
		graphics/directx12/engine_post_effects.cpp
		graphics/directx12/engine_post_effects.h
		graphics/directx12/engine_ordinary_distortion.cpp
		graphics/directx12/engine_ordinary_distortion.h
		graphics/directx12/engine_imgui.cpp
		graphics/directx12/engine_imgui.h
		graphics/directx12/engine_particles.cpp
		graphics/directx12/engine_particles.h
		graphics/directx12/engine_decals.cpp
		graphics/directx12/engine_decals.h
		graphics/directx12/engine_volumetrics.h
		graphics/directx12/engine_volumetrics.cpp
		graphics/directx12/engine_deferred_models.cpp
		graphics/directx12/engine_deferred_models.h
		graphics/directx12/deferred_ambient_pass.cpp
		graphics/directx12/deferred_ambient_pass.h
		graphics/directx12/deferred_point_pass.cpp
		graphics/directx12/deferred_point_pass.h
		graphics/directx12/engine_model_transforms.cpp
		graphics/directx12/engine_model_transforms.h
		graphics/directx12/deferred_directional_pass.cpp
		graphics/directx12/deferred_directional_pass.h
		graphics/directx12/engine_deferred_lights.cpp
		graphics/directx12/engine_deferred_lights.h
		graphics/directx12/engine_adaptive_lens_map.cpp
		graphics/directx12/engine_adaptive_lens_map.h
	)
	target_link_libraries(code PRIVATE d3d12 dxgi d3dcompiler user32)
	set(FSO_D3D12_FSR_SDK_DIR "" CACHE PATH
		"Optional matching AMD FSR SDK root for the experimental DX12 dispatch adapter (does not enable FSR)")
	mark_as_advanced(FORCE FSO_D3D12_FSR_SDK_DIR)
	if(FSO_D3D12_FSR_SDK_DIR)
		foreach(_header FidelityFX/api/include/dx12/ffx_api_dx12.h FidelityFX/upscalers/include/ffx_upscale.h)
			if(NOT EXISTS "${FSO_D3D12_FSR_SDK_DIR}/${_header}")
				message(FATAL_ERROR "Missing ${_header} in FSO_D3D12_FSR_SDK_DIR")
			endif()
		endforeach()
		target_sources(code PRIVATE
			graphics/directx12/temporal_upscaler.cpp
			graphics/directx12/temporal_upscaler.h)
		target_include_directories(code SYSTEM PRIVATE "${FSO_D3D12_FSR_SDK_DIR}")
		target_compile_definitions(code PRIVATE FSO_D3D12_FSR_ADAPTER)
		set_source_files_properties(graphics/directx12/temporal_upscaler.cpp
			PROPERTIES COMPILE_DEFINITIONS "WIN32_LEAN_AND_MEAN;NOMINMAX")
	endif()
	include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/directx12_fsr_mission_pack.cmake")
	fso_add_d3d12_private_fsr_mission(code "${CMAKE_CURRENT_SOURCE_DIR}/..")
	if(FSO_BUILD_WITH_OPENXR)
		target_sources(code PRIVATE
			graphics/directx12/native_openxr_binding.cpp
			graphics/directx12/native_openxr_binding.h
			graphics/directx12/native_openxr_swapchain.cpp
			graphics/directx12/native_openxr_swapchain.h
			graphics/directx12/native_openxr_session.cpp
			graphics/directx12/native_openxr_session.h
			graphics/directx12/native_openxr_camera.cpp
			graphics/directx12/native_openxr_camera.h
			graphics/directx12/native_openxr_eye_renderer.cpp
			graphics/directx12/native_openxr_eye_renderer.h
			graphics/directx12/native_openxr_scene_actor.cpp
			graphics/directx12/native_openxr_scene_actor.h
			graphics/directx12/native_openxr_stock_draw.cpp
			graphics/directx12/native_openxr_stock_draw.h
			graphics/directx12/native_openxr_prepared_draw.cpp
			graphics/directx12/native_openxr_prepared_draw.h
			graphics/directx12/native_openxr_model_capture.cpp
			graphics/directx12/native_openxr_model_capture.h
			graphics/directx12/native_openxr_game_preview.cpp
			graphics/directx12/native_openxr_game_preview.h)
		target_link_libraries(code PRIVATE OpenXR::headers)
		set_source_files_properties(graphics/directx12/native_openxr_binding.cpp graphics/directx12/native_openxr_swapchain.cpp
			graphics/directx12/native_openxr_session.cpp graphics/directx12/native_openxr_camera.cpp
			graphics/directx12/native_openxr_eye_renderer.cpp graphics/directx12/native_openxr_scene_actor.cpp
			graphics/directx12/native_openxr_stock_draw.cpp graphics/directx12/native_openxr_prepared_draw.cpp graphics/directx12/native_openxr_model_capture.cpp
			graphics/directx12/native_openxr_game_preview.cpp
			PROPERTIES COMPILE_DEFINITIONS "WIN32_LEAN_AND_MEAN;NOMINMAX")
	endif()
	set_source_files_properties(graphics/directx12/device.cpp graphics/directx12/viewport.cpp graphics/directx12/frame_upload.cpp graphics/directx12/solid_draw.cpp graphics/directx12/texture_upload.cpp graphics/directx12/frame_descriptors.cpp graphics/directx12/scene_targets.cpp graphics/directx12/composition_target.cpp
		graphics/directx12/buffer_store.cpp graphics/directx12/engine_buffer_hooks.cpp graphics/directx12/geometry.cpp graphics/directx12/shader_layout.cpp graphics/directx12/default_material_pass.cpp graphics/directx12/engine_bitmaps.cpp graphics/directx12/engine_primitives.cpp graphics/directx12/engine_uniforms.cpp graphics/directx12/forward_model.cpp graphics/directx12/engine_forward_models.cpp graphics/directx12/fullscreen_pass.cpp graphics/directx12/engine_frame_bridge.cpp graphics/directx12/engine_startup.cpp
		graphics/directx12/engine_direct_lens.cpp graphics/directx12/engine_batched_sprites.cpp graphics/directx12/engine_rocket_ui.cpp graphics/directx12/engine_nanovg.cpp graphics/directx12/engine_movies.cpp
		graphics/directx12/engine_shield_impact.cpp graphics/directx12/engine_post_effects.cpp graphics/directx12/engine_ordinary_distortion.cpp graphics/directx12/engine_imgui.cpp
		graphics/directx12/engine_particles.cpp
		graphics/directx12/engine_volumetrics.cpp graphics/directx12/engine_decals.cpp graphics/directx12/engine_deferred_models.cpp graphics/directx12/deferred_ambient_pass.cpp
		graphics/directx12/deferred_point_pass.cpp
		graphics/directx12/engine_model_transforms.cpp
		graphics/directx12/deferred_directional_pass.cpp graphics/directx12/engine_adaptive_lens_map.cpp
		graphics/directx12/engine_deferred_lights.cpp graphics/directx12/shadow_cascades.cpp graphics/directx12/engine_shadow_caster.cpp
		graphics/directx12/raytracing_geometry.cpp graphics/directx12/raytracing_build.cpp graphics/directx12/raytracing_scene.cpp graphics/directx12/raytracing_visibility.cpp graphics/directx12/raytracing_point_visibility.cpp graphics/directx12/stock_msaa_resolve.cpp graphics/directx12/private_msaa_pack.cpp graphics/directx12/engine_directional_ray_shadows.cpp graphics/directx12/temporal_motion_resolve.cpp graphics/directx12/stock_smaa.cpp graphics/directx12/private_compute_pack.cpp graphics/directx12/private_fsr_mission_pack.cpp
		PROPERTIES COMPILE_DEFINITIONS "WIN32_LEAN_AND_MEAN;NOMINMAX")
endif()


# Runtime fixture for the development viewport compiled into the same code
# library as the game. Normal builds do not produce or run this executable.
if(FSO_BUILD_D3D12_DEVELOPMENT AND FSO_D3D12_SHADER_PACK_DIR AND MSVC)
	add_executable(fso_dx12_viewport_probe EXCLUDE_FROM_ALL
		../tools/directx12/viewport_probe.cpp
		../freespace2/SDLGraphicsOperations.cpp
		../test/src/test_stubs.cpp)
	target_compile_definitions(fso_dx12_viewport_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
	target_include_directories(fso_dx12_viewport_probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
	target_link_libraries(fso_dx12_viewport_probe PRIVATE code)
	COPY_FILES_TO_TARGET(fso_dx12_viewport_probe)
	add_custom_target(check_d3d12_viewport
		COMMAND "$<TARGET_FILE:fso_dx12_viewport_probe>"
		COMMAND "$<TARGET_FILE:fso_dx12_viewport_probe>" --fixed-world
		COMMAND "$<TARGET_FILE:fso_dx12_viewport_probe>" --scaled-scene
		DEPENDS fso_dx12_viewport_probe
		VERBATIM)

	# Physical DXR validation is opt-in and never part of the default WARP job.
	add_executable(fso_dx12_ray_visibility_probe EXCLUDE_FROM_ALL
		../tools/directx12/ray_visibility_probe.cpp
		../test/src/test_stubs.cpp)
	target_compile_definitions(fso_dx12_ray_visibility_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
	target_include_directories(fso_dx12_ray_visibility_probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
	target_link_libraries(fso_dx12_ray_visibility_probe PRIVATE code)
	COPY_FILES_TO_TARGET(fso_dx12_ray_visibility_probe)

	if(FSO_BUILD_WITH_OPENXR)
		add_executable(fso_dx12_openxr_probe EXCLUDE_FROM_ALL
			../tools/directx12/openxr_probe.cpp
			../test/src/test_stubs.cpp)
		target_compile_definitions(fso_dx12_openxr_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
		target_include_directories(fso_dx12_openxr_probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
		target_link_libraries(fso_dx12_openxr_probe PRIVATE code OpenXR::openxr_loader)
		COPY_FILES_TO_TARGET(fso_dx12_openxr_probe)
	endif()

	if(FSO_D3D12_FSR_SDK_DIR AND FSO_D3D12_EMBED_PRIVATE_COMPUTE)
		add_executable(fso_dx12_fsr_scene_probe EXCLUDE_FROM_ALL
			../tools/directx12/fsr_scene_probe.cpp
			../freespace2/SDLGraphicsOperations.cpp
			../test/src/test_stubs.cpp)
		target_compile_definitions(fso_dx12_fsr_scene_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
		target_include_directories(fso_dx12_fsr_scene_probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
		target_link_libraries(fso_dx12_fsr_scene_probe PRIVATE code d3dcompiler)
		COPY_FILES_TO_TARGET(fso_dx12_fsr_scene_probe)
	endif()
endif()

if (MSVC)
	target_compile_definitions(code PUBLIC "PDB_DEBUGGING=1")
endif(MSVC)

TARGET_INCLUDE_DIRECTORIES(code PUBLIC ${CODE_HEADERS})
TARGET_INCLUDE_DIRECTORIES(code PUBLIC ${FREESPACE_HEADERS})

TARGET_INCLUDE_DIRECTORIES(code PUBLIC ${GENERATED_SOURCE_DIR})
TARGET_INCLUDE_DIRECTORIES(code PUBLIC ${GENERATED_SOURCE_DIR}/code)

if (FSO_BUILD_WITH_OPENGL)
	target_link_libraries(code PUBLIC OpenGL)
	if(FSO_BUILD_WITH_OPENGL_DEBUG)
		add_definitions(-DFS_OPENGL_DEBUG)
	endif()
endif()

if(FSO_BUILD_WITH_OPENXR)
	add_definitions(-DFS_OPENXR)
endif()

if(FSO_BUILD_WITH_OPENXR_DEBUG AND FSO_BUILD_WITH_OPENXR)
	add_definitions(-DFS_OPENXR_DEBUG)
endif()

TARGET_LINK_LIBRARIES(code PUBLIC openal)
TARGET_LINK_LIBRARIES(code PUBLIC ${LUA_LIBS})
TARGET_LINK_LIBRARIES(code PUBLIC ${PNG_LIBS})
TARGET_LINK_LIBRARIES(code PUBLIC ${JPEG_LIBS})
TARGET_LINK_LIBRARIES(code PUBLIC lz4)

TARGET_LINK_LIBRARIES(code PUBLIC sdl3)

if (FSO_BUILD_WITH_FFMPEG)
	TARGET_LINK_LIBRARIES(code PUBLIC ffmpeg)
endif()

TARGET_LINK_LIBRARIES(code PUBLIC utfcpp)

TARGET_LINK_LIBRARIES(code PUBLIC platform)
TARGET_LINK_LIBRARIES(code PUBLIC compiler)

target_link_libraries(code PUBLIC md5)

if (FSO_BUILD_WITH_DISCORD)
	target_link_libraries(code PUBLIC discord-rpc)
	add_definitions(-DWITH_DISCORD)
endif()

target_link_libraries(code PUBLIC libRocket)

target_link_libraries(code PUBLIC pcpnatpmp)

target_link_libraries(code PUBLIC parsers)

target_link_libraries(code PUBLIC mdns)

enable_clang_tidy(code)

IF (FSO_USE_SPEECH)
	find_package(Speech REQUIRED)
	target_link_libraries(code PUBLIC speech)
ENDIF(FSO_USE_SPEECH)

TARGET_LINK_LIBRARIES(code PUBLIC jansson)

target_link_libraries(code PUBLIC anl)

target_link_libraries(code PUBLIC imgui)
target_link_libraries(code PUBLIC implot)

IF(FSO_BUILD_WITH_OPENXR)
	target_link_libraries(code PUBLIC OpenXR::openxr_loader)
	target_include_directories(code PUBLIC OpenXR::Headers)
ENDIF()
IF(CMAKE_SYSTEM_NAME MATCHES "Linux")
	# On Linux, we need to access X11 window data.
	# On Windows, SDL already provides everything, so no need to do anything
	find_package(X11)
	target_link_libraries(code PUBLIC ${X11_LIBRARIES})
ENDIF()

# Headers for standalone "gui" on UNIX
IF(UNIX)
	TARGET_LINK_LIBRARIES(code PUBLIC ${MONGOOSE_LIBS})
ENDIF(UNIX)

IF(FSO_BUILD_TOOLS)
	ADD_SUBDIRECTORY(cfilearchiver)

	ADD_SUBDIRECTORY(cfileextractor)
ENDIF(FSO_BUILD_TOOLS)

if (FSO_RELEASE_LOGGING)
	target_compile_definitions(code PUBLIC SCP_RELEASE_LOGGING)
endif()

if (FSO_BUILD_WITH_FFMPEG)
	target_compile_definitions(code PUBLIC WITH_FFMPEG)
endif()
if (FSO_BUILD_WITH_OPENGL)
	target_compile_definitions(code PUBLIC WITH_OPENGL)
endif()
if (FSO_BUILD_WITH_VULKAN)
	target_compile_definitions(code PUBLIC WITH_VULKAN VULKAN_HPP_DISPATCH_LOADER_DYNAMIC=1 VK_NO_PROTOTYPES)
	target_include_directories(code PUBLIC Vulkan::Headers)
	target_link_libraries(code PUBLIC VulkanMemoryAllocator)
	# AMD only ships 64-bit runtimes, and 32-bit Vulkan handles aren't the pointers its API takes
	if (FSO_BUILD_WITH_FFX AND IS_64BIT)
		target_compile_definitions(code PRIVATE WITH_FFX)
		target_link_libraries(code PRIVATE ffx_portable)
	endif()
endif()

include(shaders.cmake)

target_embed_files(code FILES ${default_files_files} RELATIVE_TO "def_files")

handle_embedded_files(code)

set_precompiled_header(code "${CMAKE_CURRENT_SOURCE_DIR}/prefix_header.h")

# Ensure that Xcode generates debug symbols on macOS for Debug builds
set_target_properties(code PROPERTIES XCODE_ATTRIBUTE_GCC_GENERATE_DEBUGGING_SYMBOLS[variant=Debug] "YES")
set_target_properties(code PROPERTIES XCODE_ATTRIBUTE_COPY_PHASE_STRIP[variant=Debug] "NO")
set_target_properties(code PROPERTIES XCODE_ATTRIBUTE_STRIP_INSTALLED_PRODUCT[variant=Debug] "NO")
set_target_properties(code PROPERTIES XCODE_ATTRIBUTE_GCC_SYMBOLS_PRIVATE_EXTERN[variant=Debug] "NO")

# Prevent warnings on files with no symbols on Mac
suppress_no_symbol_warnings(code)

# Prevent GCC warnings in third-party BitOp... see GitHub #4366
suppress_file_warnings(scripting/lua/bitop/bit.c)
