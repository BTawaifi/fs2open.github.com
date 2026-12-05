set(FSO_D3D12_SHADER_PACK_DIR "" CACHE PATH "Optional directory of audited native stock DXIL shaders")

set(FSO_D3D12_LOCAL_POST_SOURCE "" CACHE FILEPATH "Optional local post-f.sdr for developer builds")
set(FSO_D3D12_LOCAL_POST_SHADERC "libshaderc.so.1" CACHE STRING "Shaderc library for local DX12 post compilation")
set(FSO_D3D12_LOCAL_POST_SPIRV_CROSS "spirv-cross" CACHE STRING "SPIRV-Cross executable for local DX12 post compilation")
set(FSO_D3D12_LOCAL_POST_DXC "dxc" CACHE STRING "DXC executable for local DX12 post compilation")

function(fso_add_d3d12_shader_pack target repo_root)
	target_sources(${target} PRIVATE
		"${repo_root}/code/graphics/directx12/shader_pack.h"
		"${repo_root}/code/graphics/directx12/shader_pack.cpp")
	set_source_files_properties("${repo_root}/code/graphics/directx12/shader_pack.cpp"
		PROPERTIES COMPILE_DEFINITIONS "WIN32_LEAN_AND_MEAN;NOMINMAX")
	if(NOT FSO_D3D12_SHADER_PACK_DIR)
		if(FSO_D3D12_LOCAL_POST_SOURCE)
			message(FATAL_ERROR "The optional local DX12 post shader requires an audited stock shader pack")
		endif()
		return()
	endif()

	find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
	get_filename_component(pack "${FSO_D3D12_SHADER_PACK_DIR}" ABSOLUTE)
	set(generator "${repo_root}/tools/directx12/emit_shader_pack.py")
	set(files "${pack}/shader-probe.json" "${pack}/pair-probe.json")
	foreach(shader stock-default_material private-xr-hud-mrt model-forward-diffuse model-forward-diffuse-hdr
			model-forward-lit model-forward-lit-hdr model-forward-glow model-forward-glow-hdr
			model-forward-lit-glow model-forward-lit-glow-hdr
			model-forward-diffuse-fog model-forward-diffuse-hdr-fog model-forward-lit-fog model-forward-lit-hdr-fog
			model-forward-glow-fog model-forward-glow-hdr-fog model-forward-lit-glow-fog model-forward-lit-glow-hdr-fog
			scene-tonemap scene-fog-depth scene-volumetric-plain scene-volumetric-edge scene-volumetric-noise scene-volumetric-edge-noise scene-bloom-bright scene-bloom-horizontal scene-bloom-vertical scene-bloom-composite scene-fxaa-luma scene-fxaa-luma-hdr scene-fxaa-low scene-fxaa-medium scene-fxaa-high scene-table-post-effects scene-lightshafts scene-copy environment-irradiance deferred-ambient-environment deferred-ambient-environment-ray-ao scene-gamma scene-gamma-hdr10 alcubierre-direct batched-sprites-color stock-rocket_ui
			stock-nanovg stock-video-yuv stock-shield_decal scene-decal-derivatives scene-decal-normal distortion-ordinary stock-particle-soft model-forward-dynamic model-forward-dynamic-batched model-forward-dynamic-hull model-forward-dynamic-batched-hull model-deferred-diffuse-hdr-dynamic model-deferred-diffuse-hdr-dynamic-batched stock-particle-soft-layer distortion-thruster model-deferred-diffuse-hdr deferred-ambient deferred-ambient-ray-ao deferred-point deferred-point-ray-visibility
			model-deferred-diffuse-hdr-batched model-forward-diffuse-hdr-hull model-forward-lit-hdr-hull
			model-forward-glow-hdr-hull model-forward-lit-glow-hdr-hull
			deferred-directional alcubierre-lens-map model-deferred-diffuse-hdr-normal-spec
			deferred-cone deferred-cone-ray-visibility alcubierre-lens-resolve model-deferred-diffuse-hdr-normal-spec-ambient
			alcubierre-entry-map deferred-tube deferred-tube-ray-visibility model-deferred-diffuse-hdr-normal-spec-ambient-glow
			model-deferred-diffuse-hdr-unlit batched-sprites-layer
			stock-shadow-caster deferred-directional-csm deferred-directional-ray-visibility model-forward-dynamic-csm model-forward-dynamic-csm-batched model-forward-dynamic-ray model-forward-dynamic-ray-batched)
		foreach(stage v f)
			list(APPEND files "${pack}/${shader}-${stage}.dxil")
		endforeach()
	endforeach()
	foreach(file IN LISTS files)
		if(NOT EXISTS "${file}")
			message(FATAL_ERROR "Missing required D3D12 shader pack member: ${file}")
		endif()
	endforeach()
	set(output "${CMAKE_CURRENT_BINARY_DIR}/d3d12-stock-shaders-${target}.cpp")
	file(GLOB_RECURSE shader_sources CONFIGURE_DEPENDS
		"${repo_root}/code/def_files/data/effects/*.sdr"
		"${repo_root}/code/def_files/data/effects/*.h")
	add_custom_command(OUTPUT "${output}"
		COMMAND "${Python3_EXECUTABLE}" "${generator}" --input "${pack}" --output "${output}"
		DEPENDS "${generator}" "${repo_root}/tools/directx12/compile_shader_probe.py"
			"${repo_root}/code/graphics/shader_types.cpp" ${files} ${shader_sources}
		COMMENT "Verify and embed stock Direct3D 12 shader bytecode"
		VERBATIM)
	target_sources(${target} PRIVATE "${output}")
	set_source_files_properties("${output}"
		PROPERTIES COMPILE_DEFINITIONS "WIN32_LEAN_AND_MEAN;NOMINMAX")
	target_compile_definitions(${target} PRIVATE FSO_D3D12_EMBEDDED_STOCK_SHADERS)
	if(FSO_D3D12_LOCAL_POST_SOURCE)
		get_filename_component(local_post "${FSO_D3D12_LOCAL_POST_SOURCE}" ABSOLUTE)
		set(local_compiler "${repo_root}/tools/directx12/compile_local_post.py")
		set(local_dir "${CMAKE_CURRENT_BINARY_DIR}/d3d12-local-post-${target}")
		set(local_header "${local_dir}/d3d12-local-post.h")
		if(NOT EXISTS "${local_post}" OR IS_DIRECTORY "${local_post}")
			message(FATAL_ERROR "Local DX12 post shader must name an existing local file")
		endif()
		add_custom_command(OUTPUT "${local_header}"
			COMMAND "${Python3_EXECUTABLE}" "${local_compiler}"
				--source "${local_post}" --output "${local_header}"
				--shaderc "${FSO_D3D12_LOCAL_POST_SHADERC}"
				--spirv-cross "${FSO_D3D12_LOCAL_POST_SPIRV_CROSS}" --dxc "${FSO_D3D12_LOCAL_POST_DXC}"
			DEPENDS "${local_post}" "${local_compiler}" "${generator}"
				"${repo_root}/tools/directx12/compile_shader_probe.py" ${shader_sources}
			COMMENT "Validate and embed the explicitly configured local Direct3D 12 post shader"
			VERBATIM)
		target_sources(${target} PRIVATE "${local_header}")
		target_include_directories(${target} PRIVATE "${local_dir}")
		target_compile_definitions(${target} PRIVATE FSO_D3D12_LOCAL_POST_SHADER)
	endif()
endfunction()
