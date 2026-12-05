set(FSO_D3D12_SHADER_PACK_DIR "" CACHE PATH "Optional directory of audited native stock DXIL shaders")

function(fso_add_d3d12_shader_pack target repo_root)
	target_sources(${target} PRIVATE
		"${repo_root}/code/graphics/directx12/shader_pack.h"
		"${repo_root}/code/graphics/directx12/shader_pack.cpp")
	set_source_files_properties("${repo_root}/code/graphics/directx12/shader_pack.cpp"
		PROPERTIES COMPILE_DEFINITIONS "WIN32_LEAN_AND_MEAN;NOMINMAX")
	if(NOT FSO_D3D12_SHADER_PACK_DIR)
		return()
	endif()

	find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
	get_filename_component(pack "${FSO_D3D12_SHADER_PACK_DIR}" ABSOLUTE)
	set(generator "${repo_root}/tools/directx12/emit_shader_pack.py")
	set(files "${pack}/shader-probe.json" "${pack}/pair-probe.json")
	foreach(shader stock-default_material model-forward-diffuse model-forward-diffuse-hdr
			model-forward-lit model-forward-lit-hdr model-forward-glow model-forward-glow-hdr
			model-forward-lit-glow model-forward-lit-glow-hdr
			model-forward-diffuse-fog model-forward-diffuse-hdr-fog model-forward-lit-fog model-forward-lit-hdr-fog
			model-forward-glow-fog model-forward-glow-hdr-fog model-forward-lit-glow-fog model-forward-lit-glow-hdr-fog
			scene-tonemap scene-fog-depth scene-volumetric-plain scene-volumetric-edge scene-volumetric-noise scene-volumetric-edge-noise scene-bloom-bright scene-bloom-horizontal scene-bloom-vertical scene-bloom-composite scene-fxaa-luma scene-fxaa-low scene-fxaa-medium scene-fxaa-high scene-table-post-effects scene-copy environment-irradiance deferred-ambient-environment scene-gamma alcubierre-direct batched-sprites-color stock-rocket_ui
			stock-nanovg stock-video-yuv stock-shield_decal scene-decal-derivatives scene-decal-normal distortion-ordinary stock-particle-soft model-forward-dynamic model-forward-dynamic-batched model-forward-dynamic-hull model-forward-dynamic-batched-hull model-deferred-diffuse-hdr-dynamic model-deferred-diffuse-hdr-dynamic-batched stock-particle-soft-layer distortion-thruster model-deferred-diffuse-hdr deferred-ambient deferred-point
			model-deferred-diffuse-hdr-batched model-forward-diffuse-hdr-hull model-forward-lit-hdr-hull
			model-forward-glow-hdr-hull model-forward-lit-glow-hdr-hull
			deferred-directional alcubierre-lens-map model-deferred-diffuse-hdr-normal-spec
			deferred-cone alcubierre-lens-resolve model-deferred-diffuse-hdr-normal-spec-ambient
			alcubierre-entry-map deferred-tube model-deferred-diffuse-hdr-normal-spec-ambient-glow
			model-deferred-diffuse-hdr-unlit batched-sprites-layer
			stock-shadow-caster deferred-directional-csm model-forward-dynamic-csm model-forward-dynamic-csm-batched)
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
endfunction()
