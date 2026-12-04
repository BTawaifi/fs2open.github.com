#pragma once

#include "globalincs/pstypes.h"

enum class ShaderSourcePolicy {
	AllowExternal,
	EmbeddedOnly,
};

SCP_string shader_load_source(const SCP_string& filename,
                              ShaderSourcePolicy policy = ShaderSourcePolicy::AllowExternal);
SCP_string shader_preprocess_includes(const SCP_string& filename, const SCP_string& source,
                                      ShaderSourcePolicy policy = ShaderSourcePolicy::AllowExternal);
SCP_string shader_preprocess_defines(const SCP_string& filename, const SCP_string& source);
