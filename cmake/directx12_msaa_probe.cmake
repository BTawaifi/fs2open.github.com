option(FSO_D3D12_EMBED_PRIVATE_MSAA "Embed audited DX12 stock deferred MSAA validation shaders" OFF)
set(FSO_D3D12_MSAA_SHADERC "libshaderc.so.1" CACHE STRING "Shaderc library for private DX12 MSAA shader audit")
set(FSO_D3D12_MSAA_SPIRV_CROSS "spirv-cross" CACHE STRING "SPIRV-Cross executable for private DX12 MSAA shader audit")
set(FSO_D3D12_MSAA_DXC "dxc" CACHE STRING "DXC executable for private DX12 MSAA shader audit")
mark_as_advanced(FORCE FSO_D3D12_MSAA_SHADERC FSO_D3D12_MSAA_SPIRV_CROSS FSO_D3D12_MSAA_DXC)

function(fso_add_d3d12_private_msaa target repo_root)
	if(NOT FSO_D3D12_EMBED_PRIVATE_MSAA)
		return()
	endif()
	if(NOT FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION)
		message(FATAL_ERROR "Private DX12 MSAA embedding requires private game validation")
	endif()
	find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
	set(tool_dir "${repo_root}/tools/directx12")
	set(effect_dir "${repo_root}/code/def_files/data/effects")
	set(output_dir "${CMAKE_CURRENT_BINARY_DIR}/d3d12-private-msaa-${target}")
	set(header "${output_dir}/d3d12-private-msaa.h")
	add_custom_command(OUTPUT "${header}"
		COMMAND "${Python3_EXECUTABLE}" -B "${tool_dir}/compile_msaa_resolve_probe.py" --embedded-header "${header}"
			--shaderc "${FSO_D3D12_MSAA_SHADERC}" --spirv-cross "${FSO_D3D12_MSAA_SPIRV_CROSS}" --dxc "${FSO_D3D12_MSAA_DXC}"
		DEPENDS "${tool_dir}/compile_msaa_resolve_probe.py" "${tool_dir}/compile_shader_probe.py"
			"${tool_dir}/emit_shader_pack.py" "${effect_dir}/msaa-f.sdr" "${effect_dir}/post-v.sdr"
			"${effect_dir}/z-compress.sdr"
		COMMENT "Audit and embed the opt-in DX12 stock deferred MSAA resolve"
		VERBATIM)
	target_sources(${target} PRIVATE "${header}")
	target_include_directories(${target} PRIVATE "${output_dir}")
	target_compile_definitions(${target} PRIVATE FSO_D3D12_PRIVATE_MSAA_SHADERS)
endfunction()
