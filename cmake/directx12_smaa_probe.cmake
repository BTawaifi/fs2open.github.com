option(FSO_D3D12_EMBED_PRIVATE_SMAA "Embed audited DX12 SMAA validation shaders without exposing a game setting" OFF)
set(FSO_D3D12_SMAA_SHADERC "libshaderc.so.1" CACHE STRING "Shaderc library for private D3D12 SMAA shader audit")
set(FSO_D3D12_SMAA_SPIRV_CROSS "spirv-cross" CACHE STRING "SPIRV-Cross executable for private D3D12 SMAA shader audit")
set(FSO_D3D12_SMAA_DXC "dxc" CACHE STRING "DXC executable for private D3D12 SMAA shader audit")

function(fso_add_d3d12_private_smaa target repo_root)
	if(NOT FSO_D3D12_EMBED_PRIVATE_SMAA)
		return()
	endif()
	if(NOT FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION)
		message(FATAL_ERROR "Private DX12 SMAA embedding requires private game validation")
	endif()
	find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
	set(tool_dir "${repo_root}/tools/directx12")
	set(effect_dir "${repo_root}/code/def_files/data/effects")
	set(output_dir "${CMAKE_CURRENT_BINARY_DIR}/d3d12-private-smaa-${target}")
	set(header "${output_dir}/d3d12-private-smaa.h")
	add_custom_command(OUTPUT "${header}"
		COMMAND "${Python3_EXECUTABLE}" "${tool_dir}/compile_smaa_probe.py" --embedded-header "${header}"
			--shaderc "${FSO_D3D12_SMAA_SHADERC}" --spirv-cross "${FSO_D3D12_SMAA_SPIRV_CROSS}" --dxc "${FSO_D3D12_SMAA_DXC}"
		DEPENDS "${tool_dir}/compile_smaa_probe.py" "${tool_dir}/compile_shader_probe.py" "${tool_dir}/emit_shader_pack.py"
			"${effect_dir}/SMAA.sdr" "${effect_dir}/post-v.sdr" "${effect_dir}/copy-f.sdr"
			"${effect_dir}/smaa-edge-v.sdr" "${effect_dir}/smaa-edge-f.sdr"
			"${effect_dir}/smaa-blend-v.sdr" "${effect_dir}/smaa-blend-f.sdr"
			"${effect_dir}/smaa-neighbour-v.sdr" "${effect_dir}/smaa-neighbour-f.sdr"
			"${effect_dir}/smaa-resolve-f.sdr"
		COMMENT "Audit and embed the opt-in DX12 SMAA validation shaders"
		VERBATIM)
	target_sources(${target} PRIVATE "${header}")
	target_include_directories(${target} PRIVATE "${output_dir}")
	target_compile_definitions(${target} PRIVATE FSO_D3D12_PRIVATE_SMAA_SHADERS)
endfunction()
