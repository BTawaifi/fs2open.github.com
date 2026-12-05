option(FSO_D3D12_EMBED_PRIVATE_COMPUTE "Embed the audited native DX12 compute validation shaders" OFF)
set(FSO_D3D12_PRIVATE_COMPUTE_DXC "dxc" CACHE STRING "DXC executable for native DX12 compute validation shaders")
mark_as_advanced(FORCE FSO_D3D12_PRIVATE_COMPUTE_DXC)

function(fso_add_d3d12_private_compute target repo_root)
	if(NOT FSO_D3D12_EMBED_PRIVATE_COMPUTE)
		return()
	endif()
	if(NOT FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION)
		message(FATAL_ERROR "Private DX12 compute embedding requires private game validation")
	endif()
	find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
	set(tool "${repo_root}/tools/directx12/compile_private_compute.py")
	set(shader_dir "${repo_root}/code/graphics/directx12")
	set(output_dir "${CMAKE_CURRENT_BINARY_DIR}/d3d12-private-compute-${target}")
	set(header "${output_dir}/d3d12-private-compute.h")
	add_custom_command(OUTPUT "${header}"
		COMMAND "${Python3_EXECUTABLE}" -B "${tool}" --dxc "${FSO_D3D12_PRIVATE_COMPUTE_DXC}" --output "${header}"
		DEPENDS "${tool}" "${shader_dir}/temporal_motion_resolve.hlsl" "${shader_dir}/raytracing_visibility.hlsl"
			"${shader_dir}/raytracing_point_visibility.hlsl" "${shader_dir}/raytracing_ambient_occlusion.hlsl"
		COMMENT "Audit and embed the opt-in DX12 motion and ray visibility compute shaders"
		VERBATIM)
	target_sources(${target} PRIVATE "${header}")
	target_include_directories(${target} PRIVATE "${output_dir}")
	target_compile_definitions(${target} PRIVATE FSO_D3D12_PRIVATE_COMPUTE_SHADERS)
endfunction()
