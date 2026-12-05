option(FSO_D3D12_EMBED_PRIVATE_FSR_MISSION "Embed audited stock mission motion and particle shaders for the private DX12 FSR route" OFF)
set(FSO_D3D12_FSR_MISSION_SHADERC "libshaderc.so.1" CACHE STRING "Shaderc library for the private DX12 FSR shader audit")
set(FSO_D3D12_FSR_MISSION_SPIRV_CROSS "spirv-cross" CACHE STRING "SPIRV-Cross for the private DX12 FSR shader audit")
set(FSO_D3D12_FSR_MISSION_DXC "dxc" CACHE STRING "DXC for the private DX12 FSR shader audit")
mark_as_advanced(FSO_D3D12_FSR_MISSION_SHADERC FSO_D3D12_FSR_MISSION_SPIRV_CROSS FSO_D3D12_FSR_MISSION_DXC)

function(fso_add_d3d12_private_fsr_mission target repo_root)
	if(NOT FSO_D3D12_EMBED_PRIVATE_FSR_MISSION)
		return()
	endif()
	if(NOT FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION OR NOT FSO_D3D12_EMBED_PRIVATE_COMPUTE OR NOT FSO_D3D12_FSR_SDK_DIR)
		message(FATAL_ERROR "Private DX12 mission FSR needs private game validation, embedded compute and the matching DX12 FSR SDK headers")
	endif()
	find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
	set(tool "${repo_root}/tools/directx12")
	set(output_dir "${CMAKE_CURRENT_BINARY_DIR}/d3d12-private-fsr-mission-${target}")
	set(header "${output_dir}/d3d12-private-fsr-mission.h")
	file(GLOB_RECURSE shader_inputs CONFIGURE_DEPENDS "${repo_root}/code/def_files/data/effects/*.sdr")
	add_custom_command(OUTPUT "${header}"
		COMMAND "${Python3_EXECUTABLE}" -B "${tool}/compile_fsr_mission_pack.py" --embedded-header "${header}"
			--shaderc "${FSO_D3D12_FSR_MISSION_SHADERC}" --spirv-cross "${FSO_D3D12_FSR_MISSION_SPIRV_CROSS}"
			--dxc "${FSO_D3D12_FSR_MISSION_DXC}"
		DEPENDS "${tool}/compile_fsr_mission_pack.py" "${tool}/compile_shader_probe.py"
			"${tool}/emit_shader_pack.py" ${shader_inputs}
		COMMENT "Audit and embed the private DX12 FSR mission shaders"
		VERBATIM)
	target_sources(${target} PRIVATE "${header}")
	target_include_directories(${target} PRIVATE "${output_dir}")
	target_compile_definitions(${target} PRIVATE FSO_D3D12_PRIVATE_FSR_MISSION_SHADERS)
endfunction()
