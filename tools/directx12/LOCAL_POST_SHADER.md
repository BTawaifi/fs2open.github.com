# Developer-only DX12 post fragment shader

Normal builds use the audited stock post shaders. There is no runtime shader
compiler or DXIL loading from a mod. A developer who controls the build and
trusts a local `post-f.sdr` can opt into this limited shader replacement:

```text
-DFSO_D3D12_SHADER_PACK_DIR=/path/to/audited-stock-pack
-DFSO_D3D12_LOCAL_POST_SOURCE=/path/to/mod/data/effects/post-f.sdr
-DFSO_D3D12_LOCAL_POST_SHADERC=/path/to/shaderc-shared-library
-DFSO_D3D12_LOCAL_POST_SPIRV_CROSS=/path/to/spirv-cross
-DFSO_D3D12_LOCAL_POST_DXC=/path/to/dxc
```

The last three flags identify the same platform-specific tools used by
`compile_shader_probe.py`. The build generates a private header from source
after checking the stock fullscreen pixel inputs, single color output, sampler,
constant types/offsets and bindings. Pass the shader source, not a downloaded
or pre-generated C++ header. This validates the interface, not the shader's
visual behavior, performance, or safety; only compile code you trust.

Start from this checkout's stock fragment and preserve the native nine-effect
mask and table contract. The build accepts one self-contained fragment. It
does not support includes, a replacement vertex shader or lightshaft shader,
new table defines or uniforms, or arbitrary existing mod shaders. A fragment
must still use the stock source texture and constant block. It runs only when
a supported table effect would ordinarily run.

At runtime the DX12 renderer selects this compiled fragment only if external
shaders are enabled and the VFS resolves `post-f.sdr` to its exact source
(LF and CRLF are equivalent). Without an enabled override or with a stock
copy, the renderer uses stock bytecode. Other replacements are rejected as
before. Rebuild after changing the shader. OpenGL and Vulkan still use their
existing shader loaders.
