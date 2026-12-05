#include "../../freespace2/SDLGraphicsOperations.h"
#include "bitmap_vfs_fixture.h"
#include "bmpman/bmpman.h"
#include "cmdline/cmdline.h"
#include "globalincs/systemvars.h"
#include "graphics/directx12/engine_startup.h"
#include "graphics/directx12/deferred_ambient_pass.h"
#include "graphics/directx12/engine_volumetrics.h"
#include "graphics/directx12/engine_adaptive_lens_map.h"
#include "graphics/directx12/engine_batched_sprites.h"
#include "graphics/directx12/engine_forward_models.h"
#include "graphics/directx12/engine_primitives.h"
#include "graphics/directx12/shader_pack.h"
#include "graphics/grinternal.h"
#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/paths/PathRenderer.h"
#include "graphics/shader_types.h"
#include "graphics/shadows.h"
#include "mod_table/mod_table.h"
#include "lighting/lighting.h"
#include "graphics/util/uniform_structs.h"
#include "mission/missionparse.h"
#include "nebula/neb.h"
#include "graphics/util/UniformBufferManager.h"
#include "graphics/uniforms.h"
#include "graphics/directx12/viewport.h"
#include "ship/alcubierre_render.h"
#include "ship/ship.h"
#include "pcxutils/pcxutils.h"
#include "pngutils/pngutils.h"
#include "render/batching.h"

#include <SDL3/SDL.h>
#include <d3d12sdklayers.h>
#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace dx = graphics::directx12;
namespace {

struct ToneMapping {
	float exposure;
	std::int32_t mode;
	float options[11]{};
};
static_assert(sizeof(ToneMapping) == 52);

void require(bool result, const char* context)
{
	if (!result) {
		throw std::runtime_error(context);
	}
}

class FixtureImGuiContext {
public:
	FixtureImGuiContext()
		: _previous(ImGui::GetCurrentContext()), _owned(ImGui::CreateContext())
	{
		ImGui::SetCurrentContext(_owned);
		ImGui::GetIO().IniFilename = nullptr;
	}
	~FixtureImGuiContext()
	{
		ImGui::DestroyContext(_owned);
		ImGui::SetCurrentContext(_previous);
	}

	FixtureImGuiContext(const FixtureImGuiContext&) = delete;
	FixtureImGuiContext& operator=(const FixtureImGuiContext&) = delete;

private:
	ImGuiContext* _previous;
	ImGuiContext* _owned;
};

using ValidationQueue = Microsoft::WRL::ComPtr<ID3D12InfoQueue>;

void attachValidationQueue(ValidationQueue& queue, ID3D12Device* device, bool debug)
{
	if (debug) {
		dx::check(device->QueryInterface(IID_PPV_ARGS(queue.ReleaseAndGetAddressOf())),
			"Read linked D3D12 validation queue");
	}
}

void checkValidationQueue(const ValidationQueue& queue, const char* suite)
{
	if (!queue) {
		return;
	}
	bool hasErrors = false;
	const auto count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
	for (UINT64 i = 0; i != count; ++i) {
		SIZE_T bytes = 0;
		dx::check(queue->GetMessage(i, nullptr, &bytes), "Size linked D3D12 validation message");
		auto storage = std::make_unique<std::byte[]>(bytes);
		auto* entry = reinterpret_cast<D3D12_MESSAGE*>(storage.get());
		dx::check(queue->GetMessage(i, entry, &bytes), "Read linked D3D12 validation message");
		if (entry->Severity == D3D12_MESSAGE_SEVERITY_ERROR || entry->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
			std::fprintf(stderr, "%s D3D12 validation: %s\n", suite, entry->pDescription);
			hasErrors = true;
		}
	}
	if (hasErrors || queue->GetNumMessagesDiscardedByMessageCountLimit()) {
		throw std::runtime_error(std::string(suite) + " debug queue contained errors or dropped messages");
	}
}

using Pixel = std::array<std::uint8_t, 4>;

os::ViewPortProperties developmentWindowProperties()
{
	os::ViewPortProperties props{};
	props.title = "FreeSpace D3D12 SDL viewport fixture";
	props.width = 360;
	props.height = 240;
	props.display = SDL_GetPrimaryDisplay();
	require(props.display != 0, "No SDL display for the development viewport");
	props.flags.set(os::ViewPortFlags::Resizeable);
	return props;
}

std::unique_ptr<os::Viewport> createDevelopmentWindow(SDLGraphicsOperations& platform)
{
	auto window = platform.createDirect3D12DevelopmentViewport(developmentWindowProperties());
	require(window && window->toSDLWindow(), "Platform failed to create a D3D12 development viewport");
	SDL_PumpEvents();
	return window;
}

void checkPixel(const Pixel& actual, const Pixel& expected)
{
	for (std::size_t i = 0; i < expected.size(); ++i) {
		if (std::abs(int(actual[i]) - int(expected[i])) > 2) {
			throw std::runtime_error("Unexpected SDL viewport output: " + std::to_string(actual[0]) + "," +
				std::to_string(actual[1]) + "," + std::to_string(actual[2]) + "," + std::to_string(actual[3]));
		}
	}
}

void present(dx::ViewportRenderer& viewport, const Pixel& expected)
{
	Pixel actual{};
	require(viewport.present(true, &actual), "SDL viewport did not present");
	checkPixel(actual, expected);
}

void drawOverlay(dx::ViewportRenderer& viewport, const Pixel& color)
{
	const auto composition = viewport.activeComposition();
	require(composition.has_value(), "The SDL viewport did not expose its active composition target");
	const dx::SolidDraw::Vertex vertices[] = {{0, 0, color}, {32, 0, color}, {0, 32, color}};
	viewport.drawSolid(vertices, 3, {0, 0, 32, 32});
}

std::optional<dx::EnginePrimitives::DrawFrame> activeMenuPrimitiveTarget(dx::ViewportRenderer& viewport)
{
	const auto target = viewport.activeComposition();
	if (!target) {
		return std::nullopt;
	}
	const auto* frame = viewport.activeFrame();
	// Use the composition descriptor, not the swap-chain RTV. The underlying
	// recording reference lives in ViewportRenderer through the callback.
	return dx::EnginePrimitives::DrawFrame{
		*frame, viewport.transientUpload(), viewport.transientDescriptors(),
		{target->rtv, {}, dx::CompositionTarget::Format, DXGI_FORMAT_UNKNOWN,
			{0, 0, static_cast<float>(target->width), static_cast<float>(target->height), 0, 1},
			{0, 0, static_cast<LONG>(target->width), static_cast<LONG>(target->height)},
			false, true},
		0.0f,
	};
}

void drawStockOverlay(screen& dispatch, const Pixel& color, bool blend, std::optional<float> sourceZ = std::nullopt)
{
	// The native viewport fixture uses the same POSITION2/COLOR4 layout as
	// game UI; the bridge also checks a negative source-Z stock POSITION3.
	struct Vertex {
		float x, y, z;
		Pixel color;
	};
	const auto z = sourceZ.value_or(0);
	const Vertex triangle[] = {{-1, 1, z, color}, {0, 1, z, color}, {-1, 0, z, color}};
	vertex_layout layout;
	layout.add_vertex_component(sourceZ ? vertex_format_data::POSITION3 : vertex_format_data::POSITION2,
		sizeof(Vertex), offsetof(Vertex, x));
	layout.add_vertex_component(vertex_format_data::COLOR4, sizeof(Vertex), offsetof(Vertex, color));
	material state;
	state.set_cull_mode(false);
	state.set_depth_mode(ZBUFFER_TYPE_NONE);
	state.set_blend_mode(blend ? ALPHA_BLEND_ALPHA_BLEND_ALPHA : ALPHA_BLEND_NONE);
	const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	try {
		dispatch.gf_update_buffer_data(buffer, sizeof(triangle), triangle);
		dispatch.gf_render_primitives(&state, PRIM_TYPE_TRIS, &layout, 0, 3, buffer, 0);
	} catch (...) {
		dispatch.gf_delete_buffer(buffer);
		throw;
	}
	dispatch.gf_delete_buffer(buffer);
}

// Use public bitmap manager entry points, not pre-staged native textures.
// The first draw must pass through bm_lock, gr_screen.gf_bm_data and
// EngineBitmaps before the stock shader samples it.
struct BitmapSession {
	BitmapSession() { bm_init(); }
	~BitmapSession() { bm_close(); }

	BitmapSession(const BitmapSession&) = delete;
	BitmapSession& operator=(const BitmapSession&) = delete;
};

struct BitmapQuad {
	float left = -1, top = 1, right = 0, bottom = 0;
	float topV = 0, bottomV = 1;
};

void drawStockBitmap(screen& dispatch, int handle, bool alphaMask, BitmapQuad placement = {})
{
	struct Vertex {
		float x, y, u, v;
	};
	const auto [left, top, right, bottom, topV, bottomV] = placement;
	const Vertex quad[] = {{left, top, 0, topV}, {left, bottom, 0, bottomV},
		{right, top, 1, topV}, {right, bottom, 1, bottomV}};
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION2, sizeof(Vertex), offsetof(Vertex, x));
	layout.add_vertex_component(vertex_format_data::TEX_COORD2, sizeof(Vertex), offsetof(Vertex, u));
	material state;
	state.set_cull_mode(false);
	state.set_depth_mode(ZBUFFER_TYPE_NONE);
	state.set_texture_map(TM_BASE_TYPE, handle);
	if (alphaMask) {
		state.set_texture_type(material::TEX_TYPE_AABITMAP);
		state.set_color(0, 255, 0, 255);
		state.set_blend_mode(ALPHA_BLEND_ALPHA_BLEND_ALPHA);
	} else {
		state.set_blend_mode(ALPHA_BLEND_NONE);
	}
	const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	try {
		dispatch.gf_update_buffer_data(buffer, sizeof(quad), quad);
		dispatch.gf_render_primitives(&state, PRIM_TYPE_TRISTRIP, &layout, 0, 4, buffer, 0);
	} catch (...) {
		dispatch.gf_delete_buffer(buffer);
		throw;
	}
	dispatch.gf_delete_buffer(buffer);
}

std::optional<dx::EngineForwardModels::Frame> activeModelTarget(dx::ViewportRenderer& viewport)
{
	const auto target = viewport.activeSceneGeometry();
	if (!target) {
		return std::nullopt;
	}
	return dx::EngineForwardModels::Frame{
		*viewport.activeFrame(), viewport.transientUpload(), viewport.transientDescriptors(),
		{target->color, target->depth,
			{0, 0, static_cast<float>(target->width), static_cast<float>(target->height), 0, 1},
			{0, 0, static_cast<LONG>(target->width), static_cast<LONG>(target->height)}},
		dx::SceneTargets::colorFormat(dx::SceneTargets::Color::Scene), dx::SceneTargets::DepthFormat,
		dx::EngineForwardModels::ClipDepth::ZeroToOne, FALSE};
}

void drawStockModel(screen& dispatch, int bitmap, bool lit, float z = 0.5f, int glow = -1,
	gr_zbuffer_type depth = ZBUFFER_TYPE_FULL, gr_alpha_blend blend = ALPHA_BLEND_NONE, bool fog = false,
	const std::function<void(model_material&)>& configure = {}, bool batched = false,
	const AlcubierreHullOptics* optics = nullptr, int normal = -1, int spec = -1, int ambient = -1,
	const std::function<void(graphics::model_uniform_data&)>& configureUniform = {})
{
	struct Vertex {
		float position[4], uv[4], normal[3], tangent[4];
		float modelId = 0;
	};
	const auto vertex = [z](float x, float y) -> Vertex {
		return {{x, y, z, 1}, {0.5f, 0.5f, 0, 1}, {0, 0, 1}, {1, 0, 0, 1}};
	};
	const Vertex vertices[] = {vertex(-1, 1), vertex(0, 1), vertex(-1, 0)};
	const std::uint16_t indices[] = {0, 1, 2};
	vertex_buffer mesh;
	mesh.stride = sizeof(Vertex);
	mesh.layout.add_vertex_component(vertex_format_data::POSITION4, mesh.stride, offsetof(Vertex, position));
	mesh.layout.add_vertex_component(vertex_format_data::TEX_COORD4, mesh.stride, offsetof(Vertex, uv));
	mesh.layout.add_vertex_component(vertex_format_data::NORMAL, mesh.stride, offsetof(Vertex, normal));
	mesh.layout.add_vertex_component(vertex_format_data::TANGENT, mesh.stride, offsetof(Vertex, tangent));
	if (batched) {
		mesh.layout.add_vertex_component(vertex_format_data::MODEL_ID, mesh.stride, offsetof(Vertex, modelId));
	}
	mesh.tex_buf.emplace_back();
	mesh.tex_buf.front().n_verts = std::size(indices);
	indexed_vertex_source source;
	source.Vbuffer_handle = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	source.Ibuffer_handle = dispatch.gf_create_buffer(BufferType::Index, BufferUsageHint::Streaming, false);
	const auto uniform = dispatch.gf_create_buffer(BufferType::Uniform, BufferUsageHint::Streaming, false);
	dispatch.gf_update_buffer_data(source.Vbuffer_handle, sizeof(vertices), vertices);
	dispatch.gf_update_buffer_data(source.Ibuffer_handle, sizeof(indices), indices);
	graphics::model_uniform_data data{};
	for (auto* matrix : {&data.modelViewMatrix, &data.modelMatrix, &data.viewMatrix, &data.projMatrix,
			&data.textureMatrix, &data.prevModelMatrix}) {
		vm_matrix4_set_identity(matrix);
	}
	for (auto& channel : data.color.a1d) {
		channel = 1;
	}
	data.effect_num = -1;
	data.warp_active = optics ? 1 : 0;
	data.blend_alpha = blend == ALPHA_BLEND_PREMULTIPLIED ? 1 : blend == ALPHA_BLEND_ADDITIVE ? 2 : 0;
	data.sBasemapIndex = bm_get_array_index(bitmap);
	data.sGlowmapIndex = glow < 0 ? -1 : bm_get_array_index(glow);
	data.sNormalmapIndex = normal < 0 ? -1 : bm_get_array_index(normal);
	data.sSpecmapIndex = spec < 0 ? -1 : bm_get_array_index(spec);
	data.sAmbientmapIndex = ambient < 0 ? -1 : bm_get_array_index(ambient);
	data.fogDensity = 0.0625f;
	data.fogColor.a1d[0] = data.fogColor.a1d[3] = 1.0f;
	// Exact ambient-only lighting makes lit and unlit output distinguishable
	// without depending on a variable exposure or point-light geometry.
	data.ambientFactor.xyz.x = 0.5f;
	data.ambientFactor.xyz.y = 0.25f;
	data.ambientFactor.xyz.z = 1.0f;
	if (configureUniform) {
		configureUniform(data);
	}
	dispatch.gf_update_buffer_data(uniform, sizeof(data), &data);
	dispatch.gf_bind_uniform_buffer(uniform_block_type::ModelData, 0, sizeof(data), uniform);
	gr_buffer_handle warpBuffer;
	if (optics) {
		graphics::model_warp_data warp{};
		graphics::uniforms::convert_model_warp(&warp, *optics);
		warpBuffer = dispatch.gf_create_buffer(BufferType::Uniform, BufferUsageHint::Streaming, false);
		dispatch.gf_update_buffer_data(warpBuffer, sizeof(warp), &warp);
		dispatch.gf_bind_uniform_buffer(uniform_block_type::ModelWarp, 0, sizeof(warp), warpBuffer);
	}
	model_material state;
	state.set_cull_mode(false);
	state.set_depth_mode(depth);
	state.set_blend_mode(blend);
	state.set_lighting(lit);
	state.set_batching(batched);
	state.set_hull_optics(optics);
	if (fog) {
		state.set_fog(255, 0, 0);
	}
	state.set_texture_map(TM_BASE_TYPE, bitmap);
	if (glow >= 0) {
		state.set_texture_map(TM_GLOW_TYPE, glow);
	}
	if (normal >= 0) {
		state.set_texture_map(TM_NORMAL_TYPE, normal);
	}
	if (spec >= 0) {
		state.set_texture_map(TM_SPECULAR_TYPE, spec);
	}
	if (ambient >= 0) {
		state.set_texture_map(TM_AMBIENT_TYPE, ambient);
	}
	if (configure) {
		configure(state);
	}
	dispatch.gf_render_model(&state, &source, &mesh, 0);
	dispatch.gf_bind_uniform_buffer(uniform_block_type::ModelData, 0, 0, {});
	if (warpBuffer.isValid()) {
		dispatch.gf_bind_uniform_buffer(uniform_block_type::ModelWarp, 0, 0, {});
		dispatch.gf_delete_buffer(warpBuffer);
	}
	dispatch.gf_delete_buffer(uniform);
	dispatch.gf_delete_buffer(source.Ibuffer_handle);
	dispatch.gf_delete_buffer(source.Vbuffer_handle);
}

void drawStockSceneModel(dx::ViewportRenderer& viewport, screen& dispatch, const dx::FullscreenPass& copy,
	int bitmap, bool lit, int glow = -1)
{
	viewport.beginScene(true);
	drawStockModel(dispatch, bitmap, lit, 0.5f, glow);
	viewport.endScene();
	viewport.beginComposition();
	viewport.compositeScene(copy, nullptr);
	viewport.endComposition(1.0f);
}

void drawScene(dx::ViewportRenderer& viewport, const dx::FullscreenPass& tone, screen& dispatch)
{
	viewport.beginScene(true);
	const auto geometry = viewport.activeSceneGeometry();
	require(geometry.has_value(), "SDL viewport did not open stock scene targets");
	constexpr std::array<float, 4> red{0.25f, 0, 0, 1};
	viewport.activeFrame()->commands->ClearRenderTargetView(geometry->color, red.data(), 0, nullptr);
	viewport.endScene();
	viewport.beginComposition();
	const ToneMapping settings{2.0f, 0};
	viewport.compositeScene(tone, &settings);
	drawStockOverlay(dispatch, {0, 255, 0, 128}, true);
	viewport.endComposition(2.0f);
}

void drawStockSprite(screen& dispatch, int bitmap, float layer = 0)
{
	struct SpriteVertex {
		float xyz[3];
		std::uint8_t rgba[4];
		float uv[4];
	};
	const SpriteVertex sprite[] = {
		{{-1,1,0}, {255,255,255,255}, {0.5f,0.5f,layer,1}},
		{{0,1,0}, {255,255,255,255}, {0.5f,0.5f,layer,1}},
		{{-1,0,0}, {255,255,255,255}, {0.5f,0.5f,layer,1}},
	};
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION3, sizeof(SpriteVertex), offsetof(SpriteVertex, xyz));
	layout.add_vertex_component(vertex_format_data::COLOR4, sizeof(SpriteVertex), offsetof(SpriteVertex, rgba));
	layout.add_vertex_component(vertex_format_data::TEX_COORD4, sizeof(SpriteVertex), offsetof(SpriteVertex, uv));
	batched_bitmap_material material;
	material_set_batched_opaque_bitmap(&material, bitmap, 1.0f);
	material.set_depth_mode(ZBUFFER_TYPE_NONE);
	const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	dispatch.gf_update_buffer_data(buffer, sizeof(sprite), sprite);
	dispatch.gf_render_primitives_batched(&material, PRIM_TYPE_TRIS, &layout, 0, 3, buffer);
	dispatch.gf_delete_buffer(buffer);
}

void drawStockRocket(screen& dispatch, int bitmap)
{
	struct Vertex { float xy[2]; std::uint8_t rgba[4]; float uv[2]; };
	const Vertex vertices[] = {
		{{8,8}, {255,255,255,255}, {0.5f,0.5f}},
		{{32,8}, {255,255,255,255}, {0.5f,0.5f}},
		{{8,32}, {255,255,255,255}, {0.5f,0.5f}},
	};
	const std::uint32_t indices[] = {0, 1, 2};
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION2, sizeof(Vertex), offsetof(Vertex, xy));
	layout.add_vertex_component(vertex_format_data::COLOR4, sizeof(Vertex), offsetof(Vertex, rgba));
	layout.add_vertex_component(vertex_format_data::TEX_COORD2, sizeof(Vertex), offsetof(Vertex, uv));
	const auto vb = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	const auto ib = dispatch.gf_create_buffer(BufferType::Index, BufferUsageHint::Streaming, false);
	dispatch.gf_update_buffer_data(vb, sizeof(vertices), vertices);
	dispatch.gf_update_buffer_data(ib, sizeof(indices), indices);
	interface_material material;
	const vec2d offset{-8, -8};
	material_set_rocket_interface(&material, bitmap, offset, std::numeric_limits<float>::infinity());
	dispatch.gf_render_rocket_primitives(&material, PRIM_TYPE_TRIS, &layout, 3, vb, ib);
	dispatch.gf_delete_buffer(ib);
	dispatch.gf_delete_buffer(vb);
}

void checkStreamedMovie(dx::EngineFrameBridge& bridge, screen& dispatch)
{
	struct Vertex { float xy[2], uv[2]; };
	const Vertex vertices[] = {
		{{0,0}, {0,0}}, {{32,0}, {1,0}}, {{0,32}, {0,1}}, {{32,32}, {1,1}},
	};
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION2, sizeof(Vertex), offsetof(Vertex, xy));
	layout.add_vertex_component(vertex_format_data::TEX_COORD2, sizeof(Vertex), offsetof(Vertex, uv));
	std::array<std::uint8_t, 4> yBacking{};
	std::uint8_t uBacking{}, vBacking{};
	const auto y = bm_create(8, 2, 2, yBacking.data(), BMP_AABITMAP);
	const auto u = bm_create(8, 1, 1, &uBacking, BMP_AABITMAP);
	const auto v = bm_create(8, 1, 1, &vBacking, BMP_AABITMAP);
	require(y >= 0 && u >= 0 && v >= 0, "Could not allocate movie fixture planes");
	std::array<std::uint8_t, 4> luma{81, 81, 81, 81};
	std::uint8_t cb = 90, cr = 240;
	dispatch.gf_update_texture(y, 8, luma.data(), 2, 2);
	dispatch.gf_update_texture(u, 8, &cb, 1, 1);
	dispatch.gf_update_texture(v, 8, &cr, 1, 1);
	luma.fill(126); cb = cr = 128; // Borrowed CPU input must not change the previous upload.

	const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	// Production immediate movie geometry can begin after unrelated vertices.
	constexpr std::size_t ByteOffset = sizeof(Vertex);
	std::array<std::uint8_t, ByteOffset + sizeof(vertices)> packed{};
	std::memcpy(packed.data() + ByteOffset, vertices, sizeof(vertices));
	dispatch.gf_update_buffer_data(buffer, packed.size(), packed.data());
	movie_material material;
	material_set_movie(&material, y, u, v, 1);
	const auto draw = [&] {
		dispatch.gf_render_movie(&material, PRIM_TYPE_TRISTRIP, &layout, 4, buffer, ByteOffset);
	};
	dispatch.gf_reset_clip();
	draw(); // Red from the first texture revisions.
	dispatch.gf_update_texture(y, 8, luma.data(), 2, 2);
	dispatch.gf_update_texture(u, 8, &cb, 1, 1);
	dispatch.gf_update_texture(v, 8, &cr, 1, 1);
	dispatch.gf_set_clip(8, 0, 16, 16, GR_RESIZE_NONE);
	draw(); // The new gray revisions must not alter the earlier red draw.
	Pixel pixel{};
	require(bridge.flip(&pixel), "Stock movie fixture did not present the first frame");
	checkPixel(pixel, {254, 0, 0, 255});
	dispatch.gf_reset_clip();
	draw();
	for (const auto handle : {y, u, v}) {
		bm_release(handle);
	}
	dispatch.gf_delete_buffer(buffer);
	require(bridge.flip(&pixel), "Stock movie fixture did not present the updated frame");
	checkPixel(pixel, {129, 129, 129, 255});
}

void checkBitmapLookup(screen& dispatch)
{
	require(static_cast<bool>(dispatch.gf_get_bitmap_from_texture), "Missing immutable DX12 lookup hook");
	int width = 0, height = 0;
	const auto release = [](ubyte* p) { vm_free(p); };
	const auto lookup = [&](int bm) {
		return std::unique_ptr<ubyte, decltype(release)>(dispatch.gf_get_bitmap_from_texture(bm, &width, &height), release);
	};
	const auto rgba = bm_load("dx12_vfs_lookup_rgba", CF_TYPE_HUD);
	const auto rgb = bm_load("dx12_vfs_lookup_rgb", CF_TYPE_HUD);
	require(rgba >= 0 && rgb >= 0, "Could not load immutable bitmap lookup fixtures");
	const std::array<ubyte, 24> rgbaExpected{1, 2, 3, 61, 4, 5, 6, 62, 7, 8, 9, 63,
		10, 11, 12, 64, 13, 14, 15, 65, 16, 17, 18, 66};
	const std::array<ubyte, 12> rgbExpected{31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42};
	const auto rgbaBytes = lookup(rgba);
	require(width == 3 && height == 2 && rgbaBytes && std::equal(rgbaExpected.begin(), rgbaExpected.end(), rgbaBytes.get()),
		"Immutable RGBA lookup changed alpha, color, or row order");
	const auto rgbBytes = lookup(rgb);
	require(width == 2 && height == 2 && rgbBytes && std::equal(rgbExpected.begin(), rgbExpected.end(), rgbBytes.get()),
		"Immutable RGB lookup changed color or stride");
	bm_release(rgb);
	bm_release(rgba);
	std::array<ubyte, 4> userPixels{6, 12, 18, 24};
	const auto user = bm_create(32, 1, 1, userPixels.data(), 0);
	require(user >= 0 && !lookup(user) && !width && !height, "Lookup cached a caller-owned bitmap");
	dispatch.gf_update_texture(user, 32, userPixels.data(), 1, 1);
	require(!lookup(user) && !width && !height, "Lookup read a streamed bitmap");
	bm_release(user);
	const auto target = bm_make_render_target(4, 4, BMP_FLAG_RENDER_TARGET_DYNAMIC);
	require(target >= 0 && !lookup(target) && !width && !height, "Lookup accepted a writable render target");
	bm_release(target, 1);
}

void checkCurrentBitmapBlob(dx::EngineFrameBridge& bridge, screen& dispatch)
{
	constexpr int width = 4, height = 3;
	const auto rt = bm_make_render_target(width, height, BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_RENDER_TARGET_DEPTH_ATTACHMENT);
	require(rt >= 0 && bm_set_render_target(rt), "Could not bind fresh current-frame PNG target");
	std::array<std::uint8_t, width * height * 4> expected{};
	const auto putRow = [&](int y, const Pixel& color) {
		for (int x = 0; x < width; ++x) {
			std::copy(color.begin(), color.end(), expected.begin() + (y * width + x) * 4);
		}
	};
	const auto compare = [&] {
		const auto png = "data:image/png;base64," + png_b64_bitmap(width, height, true, expected.data());
		require(dispatch.gf_blob_screen() == png, "Bitmap PNG did not preserve current rows, color, or transparent alpha");
		require(dispatch.rendering_to_texture == rt && dispatch.max_w == width && dispatch.max_h == height,
			"Bitmap PNG interrupted the stock offscreen target ownership");
	};
	dispatch.gf_set_clip(0, 0, width, 1, GR_RESIZE_NONE);
	dispatch.gf_set_clear_color(255, 0, 0);
	dispatch.gf_clear();
	putRow(0, {255, 0, 0, 255});
	const auto firstQuery = dispatch.gf_create_query_object ? dispatch.gf_create_query_object() : -1;
	if (firstQuery >= 0) {
		dispatch.gf_query_value(firstQuery, QueryType::Timestamp);
		require(!dispatch.gf_query_value_available(firstQuery), "Prefix timestamp resolved without submission");
	}
	dispatch.gf_push_debug_group("Current-frame PNG scope");
	compare();
	if (firstQuery >= 0) {
		require(dispatch.gf_query_value_available(firstQuery), "Accepted readback prefix did not complete its timestamp");
	}
	// The next read observes both the committed prefix and a new suffix
	// draw; clearing on resume or sampling earlier frames fails one read.
	dispatch.gf_set_clip(0, height - 1, width, 1, GR_RESIZE_NONE);
	dispatch.gf_set_clear_color(0, 0, 255);
	dispatch.gf_clear();
	putRow(height - 1, {0, 0, 255, 255});
	const auto secondQuery = dispatch.gf_create_query_object ? dispatch.gf_create_query_object() : -1;
	if (secondQuery >= 0) {
		dispatch.gf_query_value(secondQuery, QueryType::Timestamp);
		require(!dispatch.gf_query_value_available(secondQuery), "Suffix timestamp inherited completed prefix state");
	}
	compare();
	dispatch.gf_pop_debug_group();
	if (secondQuery >= 0) {
		require(dispatch.gf_query_value_available(secondQuery), "Second prefix timestamp did not resolve");
		dispatch.gf_delete_query_object(secondQuery);
	}
	if (firstQuery >= 0) {
		dispatch.gf_delete_query_object(firstQuery);
	}
	require(bm_set_render_target(-1), "Bitmap PNG did not leave a resumable target");
	bm_release(rt, 1);
	Pixel later{};
	require(bridge.flip(&later), "Bitmap PNG prefix interfered with the normal later present");

	// Make a current composition explicitly (the first bare gr_clear is
	// intentionally queued until the renderer learns the frame's intent).
	dispatch.gf_reset_clip();
	dispatch.gf_set_clear_color(0, 255, 0);
	dispatch.gf_clear();
	const auto saved = dispatch.gf_save_screen();
	require(saved >= 0, "Could not establish current onscreen composition for PNG fixture");
	dispatch.gf_free_screen(saved);
	const auto onscreen = dispatch.gf_blob_screen();
	const SCP_string prefix = "data:image/png;base64,";
	require(onscreen.rfind(prefix, 0) == 0, "Current on-screen PNG is missing");
	int w = 0, h = 0, bpp = 0;
	require(png_read_header(onscreen.substr(prefix.size()), &w, &h, &bpp) == PNG_ERROR_NONE && w > 2 && h > 2 && bpp == 32,
		"Current on-screen PNG has the wrong drawable dimensions or bit depth");
	std::vector<ubyte> display(static_cast<std::size_t>(w) * h * 4);
	for (std::size_t p = 0; p < display.size(); p += 4) display[p + 1] = display[p + 3] = 255;
	require(onscreen == prefix + png_b64_bitmap(w, h, false, display.data()),
		"Current on-screen PNG read a stale frame or failed opaque gamma composition");
	if (dispatch.max_w == w && dispatch.max_h == h && dispatch.bits_per_pixel == 32) {
		dispatch.gf_set_clip(0, 0, w, 1, GR_RESIZE_NONE);
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		std::array<ubyte, 2 * 2 * 4> pixels{};
		dispatch.gf_get_region(0, 2, 2, pixels.data());
		const std::array<ubyte, 2 * 2 * 4> region{0, 255, 0, 255, 0, 255, 0, 255,
			255, 0, 0, 255, 255, 0, 0, 255};
		require(pixels == region, "Current legacy region did not read the selected rows bottom-up");
	}
	dispatch.gf_reset_clip();
	require(bridge.flip(&later), "Onscreen PNG/region prefix interfered with the later present");
}

void checkVfsBitmaps(dx::EngineFrameBridge& bridge, screen& dispatch)
{
	dx12_fixture::BitmapVfs source;
	checkBitmapLookup(dispatch);
	const auto palettePng = bm_load("dx12_vfs_palette", CF_TYPE_HUD);
	const auto colorPcx = bm_load("dx12_vfs_color", CF_TYPE_HUD);
	const auto rawPcx = bm_load("dx12_vfs_raw", CF_TYPE_HUD);
	require(palettePng >= 0 && colorPcx >= 0 && rawPcx >= 0, "VFS fixture assets did not reach bmpman");
	const auto prime = [](int handle, int bits, UINT flags, bool raw) {
		const auto* loaded = bm_lock(handle, bits, flags);
		require(loaded != nullptr, "Could not prime a file-backed bmpman slot");
		const bool correct = loaded->bpp == bits &&
			(!raw || *reinterpret_cast<const std::uint8_t*>(loaded->data) == 5);
		bm_unlock(handle);
		require(correct, "File-backed bmpman slot decoded the wrong representation");
	};
	prime(colorPcx, 32, BMP_TEX_XPARENT, false);
	prime(rawPcx, 8, BMP_AABITMAP | BMP_MASK_BITMAP, true);

	std::uint8_t guard = 123;
	require(pcx_read_bitmap("dx12_vfs_raw", &guard, nullptr, 1, true, false, CF_TYPE_HUD, 1, 1) ==
		PCX_ERROR_READING && guard == 123, "PCX decoder did not reject a header mismatch before writing");

	const auto check = [&](int handle, bool mask, const Pixel& expected) {
		dispatch.gf_setup_frame();
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		drawStockBitmap(dispatch, handle, mask);
		Pixel actual{};
		require(bridge.flip(&actual), "File-backed bitmap frame did not present");
		checkPixel(actual, expected);
	};
	check(palettePng, false, {32, 96, 160, 255});
	check(colorPcx, false, {255, 0, 255, 255});
	check(colorPcx, true, {170, 85, 0, 255});
	check(rawPcx, true, {170, 85, 0, 255});
	check(rawPcx, false, {255, 0, 255, 255});
	check(colorPcx, false, {255, 0, 255, 255});
	for (auto handle : {palettePng, colorPcx, rawPcx}) {
		bm_release(handle);
	}

	// The stock generic EFF streamer updates the file-backed first handle
	// with the decoded bytes of another still, rather than a user bitmap.
	const auto first = bm_load("dx12_vfs_anim_0000", CF_TYPE_HUD);
	const auto next = bm_load("dx12_vfs_anim_0001", CF_TYPE_HUD);
	require(first >= 0 && next >= 0, "Could not load the EFF streaming frame handles");
	check(first, false, {0, 255, 0, 255});
	const auto* nextFrame = bm_lock(next, 32, BMP_TEX_NONCOMP);
	require(nextFrame && (nextFrame->bpp == 24 || nextFrame->bpp == 32), "Could not decode the streamed EFF color frame");
	dispatch.gf_update_texture(first, nextFrame->bpp, reinterpret_cast<const ubyte*>(nextFrame->data),
		nextFrame->w, nextFrame->h);
	bm_unlock(next);
	// A later CPU lock of the first frame must not undo the streamed GPU revision.
	require(bm_lock(first, 32, BMP_TEX_NONCOMP) != nullptr, "Could not lock the original EFF frame");
	bm_unlock(first);
	check(first, false, {0, 0, 255, 255});
	bm_release(next);
	bm_release(first);

	// HUD APNG passes 32-bit packed color while requesting R8 coverage.
	Pixel packedHud{180, 240, 90, 128}; // BGRA; stock luminance x alpha = 85.
	const auto hud = bm_create(32, 1, 1, packedHud.data(), 0);
	require(hud >= 0, "Could not create packed HUD stream fixture");
	dispatch.gf_update_texture(hud, 8, packedHud.data(), 1, 1);
	check(hud, true, {170, 85, 0, 255});
	bm_release(hud);

	int frames = 0;
	const auto animation = bm_load_animation("dx12_vfs_anim", &frames, nullptr, nullptr, nullptr, false, CF_TYPE_HUD);
	require(animation >= 0 && frames == 2 && bm_is_texture_array(animation),
		"VFS fixture did not supply a homogeneous stock EFF animation");
	drawStockSprite(dispatch, animation, 1);
	bridge.discardFrame();
	for (int layer = 0; layer < frames; ++layer) {
		drawStockSprite(dispatch, animation, static_cast<float>(layer));
		if (layer == frames - 1) {
			bm_release(animation);
		}
		Pixel actual{};
		require(bridge.flip(&actual), "Stock animated array frame did not present");
		checkPixel(actual, layer == 0 ? Pixel{0, 255, 0, 255} : Pixel{0, 0, 255, 255});
	}
	const auto apng = bm_load_animation("dx12_vfs_apng", &frames, nullptr, nullptr, nullptr, false, CF_TYPE_HUD);
	require(apng >= 0 && frames == 2 && bm_is_texture_array(apng), "VFS fixture did not load the stock APNG array");
	for (int layer = 0; layer < frames; ++layer) {
		drawStockSprite(dispatch, apng, static_cast<float>(layer));
		Pixel actual{};
		require(bridge.flip(&actual), "Stock APNG array frame did not present");
		checkPixel(actual, layer == 0 ? Pixel{255, 0, 0, 255} : Pixel{0, 0, 255, 255});
	}
	bm_release(apng);
}

void runFrameBridge(bool debug, ValidationQueue& diagnostics)
{
	SDLGraphicsOperations platform;
	const auto props = developmentWindowProperties();
	struct RestoreScreen {
		screen previous;
		~RestoreScreen() { gr_screen = std::move(previous); }
	} restoreScreen{std::move(gr_screen)};
	gr_screen = {};
	auto& dispatch = gr_screen;
	dispatch.max_w = static_cast<int>(props.width);
	dispatch.max_h = static_cast<int>(props.height);
	dispatch.rendering_to_texture = -1;
	dispatch.clip_width = dispatch.max_w;
	dispatch.clip_height = dispatch.max_h;
	dispatch.clip_right = dispatch.max_w - 1;
	dispatch.clip_bottom = dispatch.max_h - 1;
	unsigned restored = 0;
	dispatch.gf_setup_frame = [&restored] { ++restored; };
	FixtureImGuiContext imgui;
	struct RestoreCascadeInputs {
		SCP_vector<float> distance, smoothness;
		int cockpit, world;
		~RestoreCascadeInputs() {
			Shadow_distances = std::move(distance);
			Shadow_smoothness_factor = std::move(smoothness);
			Num_cockpit_shadow_cascades = cockpit;
			Num_shadow_cascades = world;
		}
	} restoreCascadeInputs{std::move(Shadow_distances), std::move(Shadow_smoothness_factor),
		Num_cockpit_shadow_cascades, Num_shadow_cascades};
	Shadow_distances = {0.25f, 1.0f, 200.0f, 1000.0f};
	Shadow_smoothness_factor.assign(4, 1.0f / 300.0f);
	Num_cockpit_shadow_cascades = Num_shadow_cascades = 2;
	{
		dx::EngineFrameBridge::Options options{};
		options.stockShadowCaster = true;
		options.stockForwardCsm = true;
		bool deferredFixture = false;
		bool pointFixture = false;
		bool directionalFixture = false;
		bool coneFixture = false;
		bool tubeFixture = false;
		AntiAliasMode aaFixture = AntiAliasMode::None;
		options.antiAliasing = [&] { return aaFixture; };
		options.warp = true;
		options.debug = debug;
		options.timestamps = true;
		options.directLens = true;
		options.adaptiveLensMapDivisor = 3;
		options.adaptiveExactEntry = true;
		options.sharedAlcubierreLayers = true;
		options.ordinaryDistortion = true;
		options.imgui = true;
		options.softParticles = true;
		options.deferredAmbient = vmd_zero_vector;
		options.deferredAmbient->xyz.y = 0.5f;
		options.deferredPointLights = [&] {
			std::vector<dx::EngineFrameBridge::Options::PointLight> lights;
			if (pointFixture) {
				dx::EngineFrameBridge::Options::PointLight light{};
				vm_matrix4_set_identity(&light.modelView);
				vm_matrix4_set_identity(&light.projection);
				light.modelView.a1d[12] = -1;
				light.modelView.a1d[13] = 1;
				light.modelView.a1d[14] = -0.15f;
				light.projection.a1d[10] = 0.1f;
				light.radius = 0.8f;
				light.sourceRadius = 0.05f;
				light.diffuse.xyz.y = 2.0f;
				lights.push_back(light);
			}
			return lights;
		};
		options.deferredDirectionalLights = [&] {
			std::vector<dx::EngineFrameBridge::Options::DirectionalLight> lights;
			if (directionalFixture) {
				auto green = vmd_zero_vector;
				green.xyz.y = 0.25f;
				lights.push_back({green, vmd_z_vector});
			}
			return lights;
		};
		options.deferredConeLights = [&] {
			std::vector<dx::EngineFrameBridge::Options::ConeLight> lights;
			if (coneFixture) {
				dx::EngineFrameBridge::Options::ConeLight light{};
				vm_matrix4_set_identity(&light.volume.modelView);
				vm_matrix4_set_identity(&light.volume.projection);
				light.volume.modelView.a1d[12] = -1;
				light.volume.modelView.a1d[13] = 1;
				light.volume.modelView.a1d[14] = -0.15f;
				light.volume.projection.a1d[10] = 0.1f;
				light.volume.radius = 0.8f;
				light.volume.diffuse.xyz.y = 2.0f;
				light.direction.xyz.z = -1;
				light.outerAngle = 0.5f;
				light.innerAngle = 0.8f;
				lights.push_back(light);
			}
			return lights;
		};
		options.deferredTubeLights = [&] {
			std::vector<dx::EngineFrameBridge::Options::TubeLight> lights;
			if (tubeFixture) {
				dx::EngineFrameBridge::Options::TubeLight light{};
				light.volume.modelView = {};
				light.volume.modelView.a1d[1] = 1;
				light.volume.modelView.a1d[6] = 1;
				light.volume.modelView.a1d[8] = 1;
				light.volume.modelView.a1d[12] = -1.9f;
				light.volume.modelView.a1d[13] = 1;
				light.volume.modelView.a1d[14] = -0.15f;
				light.volume.modelView.a1d[15] = 1;
				vm_matrix4_set_identity(&light.volume.projection);
				light.volume.projection.a1d[10] = 0.1f;
				light.volume.radius = 0.8f;
				light.volume.sourceRadius = 0.05f;
				light.volume.diffuse.xyz.y = 2.0f;
				light.segmentLength = 0.75f;
				lights.push_back(light);
			}
			return lights;
		};
		options.toneMapping = [&]() -> std::optional<dx::EngineFrameBridge::ToneMapping> {
			return deferredFixture ? std::optional{dx::EngineFrameBridge::ToneMapping{}} : std::nullopt;
		};
		float fixtureGamma = 1.0f;
		options.gamma = [&fixtureGamma] { return fixtureGamma; };
		Pixel green{0, 255, 0, 255}, blue{255, 0, 0, 255}, translucentBlue{255, 0, 0, 128}; // BGRA
		auto startup = dx::EngineStartup::bootstrapGameWindow(std::make_unique<SDLGraphicsOperations>(), props, options,
			static_cast<int>(props.width), static_cast<int>(props.height));
		auto& bridge = startup->frameBridge();
		attachValidationQueue(diagnostics, bridge.nativeDeviceForDiagnostics(), debug);
		bool shaderRefreshComplete = false;
		int shaderRefreshCallbacks = 0;
		dispatch.gf_recompile_all_shaders([&](std::size_t current, std::size_t total) {
			++shaderRefreshCallbacks;
			shaderRefreshComplete = (current + 1) == total; // Match the stock Options popup.
		});
		require(shaderRefreshCallbacks == 1 && shaderRefreshComplete,
			"Embedded shader refresh did not leave the stock Options popup complete");
		{
			struct RestoreGammaAndClear {
				screen& dispatch;
				color savedClear;
				int noGamma;
				~RestoreGammaAndClear()
				{
					dispatch.current_clear_color = savedClear;
					Cmdline_no_set_gamma = noGamma;
				}
			} restore{dispatch, dispatch.current_clear_color, Cmdline_no_set_gamma};
			int width = 0, height = 0;
			require(SDL_GetWindowSizeInPixels(startup->viewport().toSDLWindow(), &width, &height) &&
				width > 0 && height > 0, "Could not query the gamma fixture drawable");
			fixtureGamma = 2.0f;
			for (const int noGamma : {0, 1}) {
				Cmdline_no_set_gamma = noGamma;
				dispatch.gf_reset_clip();
				dispatch.gf_set_clear_color(64, 64, 64);
				dispatch.gf_clear();
				const auto saved = dispatch.gf_save_screen();
				require(saved >= 0, "Could not establish a composition for the gamma fixture");
				dispatch.gf_free_screen(saved);
				const auto png = dispatch.gf_blob_screen();
				Pixel display{};
				require(bridge.flip(&display), "Gamma opt-out fixture did not present");
				const auto expected = static_cast<std::uint8_t>(noGamma ? 64 : 128);
				checkPixel(display, {expected, expected, expected, 255});
				std::vector<ubyte> rgba(static_cast<std::size_t>(width) * height * display.size());
				for (std::size_t offset = 0; offset < rgba.size(); offset += display.size()) {
					std::copy(display.begin(), display.end(), rgba.begin() + offset);
				}
				require(png == "data:image/png;base64," + png_b64_bitmap(width, height, false, rgba.data()),
					"Current PNG and DX12 present disagree on stock gamma opt-out");
			}
			fixtureGamma = 1.0f;
		}
		require(shadow_cascade_params_initialized() && !dispatch.gf_is_capable(gr_capability::CAPABILITY_SHADOWS),
			"Private native shadows should own cascade storage without advertising public support");
		{
			const auto glow = Glowpoint_override;
			const auto previousDepth = dispatch.gf_zbuffer_get();
			auto worldEye = vmd_zero_vector;
			worldEye.xyz.x = 4.0f;
			auto cockpitEye = vmd_zero_vector;
			matrix4 world{}, cockpit{};
			for (const bool discard : {true, false}) {
				dispatch.gf_scene_texture_begin();
				dispatch.gf_shadow_map_start(&world, &vmd_identity_matrix, &worldEye, true);
				dispatch.gf_shadow_map_start(&cockpit, &vmd_identity_matrix, &cockpitEye, false);
				require(Glowpoint_override && !bridge.stockShadowDepth() &&
					std::memcmp(world.a1d, cockpit.a1d, sizeof(world.a1d)) != 0,
					"Stock cockpit subpass must change view without exposing an open array");
				if (discard) {
					bridge.discardFrame();
					require(!bridge.stockShadowDepth(), "Discard exposed an old native shadow array");
				} else {
					dispatch.gf_shadow_map_end();
					const auto sample = bridge.stockShadowDepth();
					require(sample && sample->view.Texture2DArray.ArraySize == 4,
						"Shared native pass did not publish every world and cockpit cascade");
					shadow_end_frame();
					require(bridge.stockShadowDepth().has_value(), "Preview cleanup removed the current world cascades");
					dispatch.gf_zbuffer_set(previousDepth);
					dispatch.gf_scene_texture_end();
					require(bridge.flip(), "Shared native shadow scope fixture did not present");
				}
				require(Glowpoint_override == glow, "Shared shadow scope did not restore Glowpoint state");
			}
		}
		{
			const auto previousDepth = dispatch.gf_zbuffer_get();
			for (const bool openComposition : {false, true}) {
				// Stock menus can cast before their first visible draw or after
				// a background has already opened the SDR composition.
				if (openComposition) {
					dispatch.gf_clear();
					// Saving the queued clear opens composition through the
					// same desktop dispatch, without a game asset dependency.
					const auto background = dispatch.gf_save_screen();
					require(background >= 0, "Menu shadow fixture could not open its background composition");
					dispatch.gf_free_screen(background);
				}
				matrix4 previewView{};
				auto previewEye = vmd_zero_vector;
				dispatch.gf_shadow_map_start(&previewView, &vmd_identity_matrix, &previewEye, true);
				require(!bridge.stockShadowDepth(), "Menu cascade was exposed while writing");
				dispatch.gf_shadow_map_end();
				require(bridge.stockShadowDepth().has_value(), "Menu preview caster did not publish its cascade lease");
				shadow_end_frame();
				require(!bridge.stockShadowDepth(), "A completed menu preview leaked cascades into later draws");
				dispatch.gf_zbuffer_set(previousDepth);
				require(bridge.flip(), "Private native menu shadow lease fixture did not present");
			}
		}
		require(bridge.hasTimestamps() && dispatch.gf_is_capable(gr_capability::CAPABILITY_TIMESTAMP_QUERY),
			"Private WARP startup did not expose GPU timestamps");
		{
			const auto stamp = dispatch.gf_create_query_object();
			require(stamp >= 0, "Could not allocate a timestamp handle");
			dispatch.gf_query_value(stamp, QueryType::Timestamp);
			require(!dispatch.gf_query_value_available(stamp), "Timestamp was visible before submission");
			Pixel capture{};
			require(bridge.flip(&capture), "Timestamp fixture could not submit its recording");
			require(dispatch.gf_query_value_available(stamp) && dispatch.gf_get_query_value(stamp) > 0,
				"Submitted timestamp was unavailable or empty");
			dispatch.gf_query_value(stamp, QueryType::Timestamp);
			require(dispatch.gf_get_query_value(stamp) == 0, "Timestamp reissue leaked the preceding result");
			bridge.discardFrame();
			require(dispatch.gf_query_value_available(stamp) && dispatch.gf_get_query_value(stamp) == 0,
				"Discarded timestamp returned a stale GPU result");
			dispatch.gf_delete_query_object(stamp);
		}
		require(os::getMainViewport() == &startup->viewport() &&
			os::getSDLMainWindow() == startup->viewport().toSDLWindow(),
			"Private startup did not register its live SDL main viewport");
		const auto missing = dx::missingGameDispatch(dispatch);
		const auto missingHook = [&missing](const std::string& name) {
			return std::find(missing.begin(), missing.end(), name) != missing.end();
		};
		require(!missingHook("gf_render_movie") && !missingHook("gf_sync_fence") &&
			!missingHook("gf_get_property") && !Gr_inited,
			"DX12 desktop startup audit accepted incomplete game hooks or omitted native properties");
		require(dispatch.gf_maybe_create_shader(SDR_TYPE_DEFAULT_MATERIAL, 0) >= 0 &&
			dispatch.gf_maybe_create_shader(SDR_TYPE_BATCHED_BITMAP, 0) >= 0 &&
			dispatch.gf_maybe_create_shader(SDR_TYPE_ROCKET_UI, 0) >= 0 &&
			dispatch.gf_maybe_create_shader(SDR_TYPE_BATCHED_BITMAP, SDR_FLAG_EFFECT_LAYERING) >= 0 &&
			dispatch.gf_maybe_create_shader(SDR_TYPE_BATCHED_BITMAP, SDR_FLAG_EFFECT_LAYERING | 0x80000000u) < 0,
			"Private shader warmup did not distinguish audited and unavailable stock variants");
		bool rejectedDuplicate = false;
		try {
			dx::EngineStartup duplicate(platform, props, options);
		} catch (const std::logic_error&) {
			rejectedDuplicate = true;
		}
		require(rejectedDuplicate, "Startup allowed a second owner of global bitmap manager state");
		{
			std::array<float, 3> vertices{};
			std::uint16_t index = 0;
			std::size_t vertexOffset = 0, indexOffset = 0;
			gr_buffer_handle vertexHandle, indexHandle;
			gr_heap_allocate(GpuHeap::ModelVertex, sizeof(vertices), vertices.data(), vertexOffset, vertexHandle);
			gr_heap_allocate(GpuHeap::ModelIndex, sizeof(index), &index, indexOffset, indexHandle);
			require(vertexHandle.isValid() && indexHandle.isValid() && gr_get_memory_stats().model_heap_valid,
				"Private startup omitted real stock model heaps");
			gr_heap_deallocate(GpuHeap::ModelIndex, indexOffset);
			gr_heap_deallocate(GpuHeap::ModelVertex, vertexOffset);
		}
		const auto greenBitmap = bm_create(32, 1, 1, green.data(), BMP_TEX_XPARENT);
		const auto blueBitmap = bm_create(32, 1, 1, blue.data(), BMP_TEX_XPARENT);
		const auto translucentBitmap = bm_create(32, 1, 1, translucentBlue.data(), BMP_TEX_XPARENT);
		require(greenBitmap >= 0 && blueBitmap >= 0 && translucentBitmap >= 0,
			"Startup did not make stock bitmap manager available");
		vm_matrix4_set_identity(&gr_projection_matrix);
		vm_matrix4_set_identity(&gr_model_view_matrix);
		dispatch.gf_setup_frame();
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		const auto pendingFence = dispatch.gf_sync_fence();
		require(!dispatch.gf_sync_wait(pendingFence, 0), "A frame fence was ready before page flip");
		Pixel pixel{};
		require(bridge.flip(&pixel), "Stock menu frame did not present through the bridge");
		require(dispatch.gf_sync_wait(pendingFence, 0), "The readback-completed frame fence did not resolve");
		dispatch.gf_sync_delete(pendingFence);
		checkPixel(pixel, {255, 0, 0, 255});

		// Pause and popup can capture the previous on-screen composition
		// before there is a newly opened draw target.
		const int saved = dispatch.gf_save_screen();
		require(saved >= 0 && dispatch.gf_save_screen() == -1, "Stock screen save did not reject nested capture");
		dispatch.gf_set_clear_color(0, 255, 0);
		dispatch.gf_clear();
		dispatch.gf_restore_screen(saved);
		dispatch.gf_free_screen(saved); // Native source still in use by this list.
		require(bridge.flip(&pixel), "Stock screen restore did not present");
		checkPixel(pixel, {255, 0, 0, 255});

		dispatch.gf_bm_page_in_start();
		require(dispatch.gf_preload(greenBitmap, 0) == 1, "Native preloader did not record stock bitmap upload");
		drawStockBitmap(dispatch, greenBitmap, false); // Game busy graphics flushes queued preloads.
		require(bridge.flip(&pixel), "Native preloaded bitmap did not present");
		checkPixel(pixel, {0, 255, 0, 255});
		require(dispatch.gf_preload(blueBitmap, 0) == 1, "Native page-in did not resume after rendering");
		dispatch.gf_bm_page_in_end();
		drawStockBitmap(dispatch, blueBitmap, false);
		require(bridge.flip(&pixel), "Native end-of-paging bitmap did not present");
		checkPixel(pixel, {0, 0, 255, 255});

		// Native stock forward receiver with an empty cascade vs a depth-only
		// caster. Both geometry variants use the real cascade and light blocks.
		{
			struct Params {
				graphics::shadow_cascade_static_data common;
				matrix4 projection;
				vec4 distance, smoothness, penumbra;
			} params{};
			static_assert(sizeof(Params) == 224 && offsetof(Params, projection) == 112);
			params.common.cascade_count = 1;
			params.distance.a1d[0] = 50.0f;
			params.smoothness.a1d[0] = 0.01f;
			params.penumbra.a1d[0] = -1.0f;
			vm_matrix4_set_identity(&params.common.shadow_mv_matrix);
			vm_matrix4_set_identity(&params.projection);
			params.projection.a1d[10] = -1.0f;
			graphics::shadow_uniform_data draw{};
			vm_matrix4_set_identity(&draw.modelViewMatrix);
			vm_matrix4_set_identity(&draw.modelMatrix);
			// The receiver occupies the upper-left of the camera. Limit
			// casters to positive world Y so the wrong shadow row cannot
			// still look correct; submit only the stock clockwise face.
			const float vertices[][4]{{-1,0.25f,0.25f,0}, {-1,1,0.25f,0},
				{1,0.25f,0.25f,0}, {1,1,0.25f,0}};
			const std::uint16_t indices[]{0, 2, 1, 1, 2, 3};
			const auto buffer = [&](BufferType type, const void* bytes, std::size_t size) {
				const auto handle = dispatch.gf_create_buffer(type, BufferUsageHint::Streaming, false);
				dispatch.gf_update_buffer_data(handle, size, bytes);
				return handle;
			};
			vertex_buffer mesh;
			mesh.stride = sizeof(vertices[0]);
			mesh.layout.add_vertex_component(vertex_format_data::POSITION3, mesh.stride, 0);
			mesh.layout.add_vertex_component(vertex_format_data::MODEL_ID, mesh.stride, 3 * sizeof(float));
			mesh.tex_buf.emplace_back();
			mesh.tex_buf.front().n_verts = std::size(indices);
			indexed_vertex_source source;
			source.Vbuffer_handle = buffer(BufferType::Vertex, vertices, sizeof(vertices));
			source.Ibuffer_handle = buffer(BufferType::Index, indices, sizeof(indices));
			const auto drawData = buffer(BufferType::Uniform, &draw, sizeof(draw));
			const auto cascades = buffer(BufferType::Uniform, &params, sizeof(params));
			for (const bool batched : {false, true}) {
				Pixel lit{};
				for (const bool blocker : {false, true}) {
					dispatch.gf_scene_texture_begin();
					dispatch.gf_set_viewport(0, 0, dispatch.max_w, dispatch.max_h);
					matrix4 transform;
					vm_matrix4_set_identity(&transform);
					transform.a1d[15] = 0;
					dispatch.gf_update_transform_buffer(&transform, sizeof(transform));
					require(bridge.beginStockShadowCast(8, 1), "Native shadow fixture could not open a cascade");
					dispatch.gf_bind_uniform_buffer(uniform_block_type::ShadowCascadeParams, 0, sizeof(params), cascades);
					if (blocker) {
						dispatch.gf_render_shadow_draw(drawData, 0, sizeof(draw), &mesh, &source, 0);
					}
					bridge.finishStockShadowCast();
					drawStockModel(dispatch, greenBitmap, true, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false,
						[](model_material& material) { material.set_shadow_receiving(true); }, batched, nullptr, -1, -1, -1,
						[](graphics::model_uniform_data& data) {
							data.n_lights = 1;
							data.lights[0].light_type = LT_DIRECTIONAL;
							data.lights[0].position.xyzw.z = 1.0f;
							data.lights[0].diffuse_color.xyz.y = 3.0f;
						});
					dispatch.gf_scene_texture_end();
					require(bridge.flip(&pixel), "Native forward CSM receiver did not present");
					if (blocker) {
						require(pixel[1] > 25 && lit[1] > pixel[1] + 35 && pixel[3] == 255,
							"Native forward CSM did not shade a visible stock directional light");
					} else {
						lit = pixel;
					}
				}
			}
			dispatch.gf_bind_uniform_buffer(uniform_block_type::ShadowCascadeParams, 0, 0, {});
			for (const auto id : {source.Vbuffer_handle, source.Ibuffer_handle, drawData, cascades}) {
				dispatch.gf_delete_buffer(id);
			}
			// Shared target-box queuing leaves the receiver bit on lit models.
			// No world/cockpit cascade belongs to their composition camera.
			dispatch.gf_set_clear_color(0, 0, 0);
			dispatch.gf_clear();
			drawStockModel(dispatch, greenBitmap, true, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false,
				[](model_material& material) { material.set_shadow_receiving(true); });
			require(bridge.flip(&pixel), "Lit HUD receiver without a world cascade could not present");
			require(pixel[1] > 25 && pixel[0] == 0 && pixel[2] == 0 && pixel[3] == 255,
				"Lit HUD target did not draw without a world cascade");
		}

		{
			struct RestoreNear { float value = gr_near_plane; ~RestoreNear() { gr_near_plane = value; } } restoreNear;
			gr_near_plane = 0.1f;
			deferredFixture = true;
			Pixel normalPixels{255, 128, 0, 128};
			Pixel specPixels{96, 96, 96, 128};
			Pixel aoPixels{0, 255, 128, 255};
			Pixel emissivePixels{0, 0, 128, 255};
			const int normal = bm_create(32, 1, 1, normalPixels.data(), BMP_TEX_XPARENT);
			const int spec = bm_create(32, 1, 1, specPixels.data(), BMP_TEX_XPARENT);
			const int ao = bm_create(32, 1, 1, aoPixels.data(), BMP_TEX_XPARENT);
			const int emissive = bm_create(32, 1, 1, emissivePixels.data(), BMP_TEX_XPARENT);
			require(normal >= 0 && spec >= 0 && ao >= 0 && emissive >= 0, "Could not create deferred model maps");
			for (int pass = 0; pass < 10; ++pass) {
				const bool batched = pass == 1;
				const bool unlit = pass == 9;
				pointFixture = pass == 2;
				directionalFixture = pass == 3 || unlit;
				coneFixture = pass == 4;
				const bool emissiveFixture = pass == 7;
				tubeFixture = pass == 8;
				const bool aoFixture = pass >= 5 && pass <= 7;
				const bool mapped = (directionalFixture && !unlit) || aoFixture;
				if (pass == 6) {
					aoPixels = {0, 128, 255, 255}; // Green reduces albedo, red leaves ambient visibility.
					dispatch.gf_update_texture(ao, 32, aoPixels.data(), 1, 1);
				}
				dispatch.gf_scene_texture_begin();
				dispatch.gf_deferred_lighting_begin(true);
				if (batched) {
					matrix4 transform;
					vm_matrix4_set_identity(&transform);
					transform.a1d[12] = 2;
					transform.a1d[15] = 0; // Stock batch visibility marker.
					dispatch.gf_update_transform_buffer(&transform, sizeof(transform));
				}
				drawStockModel(dispatch, greenBitmap, !unlit, -0.5f, emissiveFixture ? emissive : -1,
					ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false,
					[](model_material& material) {
						material.set_high_dynamic_range(true);
						material.set_deferred_lighting(true);
					}, batched, nullptr, mapped ? normal : -1, mapped ? spec : -1, aoFixture ? ao : -1);
				dispatch.gf_deferred_lighting_end();
				dispatch.gf_deferred_lighting_finish();
				dispatch.gf_scene_texture_end();
				require(bridge.flip(&pixel), "Private G-buffer and stock lighting did not present");
				if (unlit) {
					checkPixel(pixel, {0, 255, 0, 255});
				} else if (pointFixture || directionalFixture || coneFixture || tubeFixture) {
					require(!pixel[0] && pixel[1] > 190 && !pixel[2], "Stock light did not add to the ambient pixel");
				} else if (emissiveFixture) {
					require(pixel[0] > 100 && pixel[1] > 125 && !pixel[2],
						"Deferred glow was not preserved when the emissive target seeded lighting");
				} else {
					checkPixel(pixel, batched ? Pixel{0, 0, 0, 255} :
						aoFixture ? Pixel{0, 136, 0, 255} : Pixel{0, 186, 0, 255});
				}
			}
			// The ordinary stock warp clip plane must work without routing an
			// opaque ship through forward rendering. Use the same geometry and
			// plane normal, moving only the plane across the ship.
			pointFixture = directionalFixture = coneFixture = tubeFixture = false;
			for (const bool batched : {false, true}) {
				for (const bool clippedAway : {false, true}) {
					dispatch.gf_scene_texture_begin();
					dispatch.gf_deferred_lighting_begin(true);
					if (batched) {
						matrix4 transform;
						vm_matrix4_set_identity(&transform);
						transform.a1d[15] = 0; // Stock batch visibility marker.
						dispatch.gf_update_transform_buffer(&transform, sizeof(transform));
					}
					const float planeZ = clippedAway ? 0.0f : -1.0f;
					drawStockModel(dispatch, greenBitmap, true, -0.5f, -1,
						ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false, [planeZ](model_material& material) {
							material.set_high_dynamic_range(true);
							material.set_deferred_lighting(true);
							auto normal = vmd_zero_vector;
							auto position = vmd_zero_vector;
							normal.xyz.z = 1.0f;
							position.xyz.z = planeZ;
							material.set_clip_plane(normal, position);
						}, batched, nullptr, -1, -1, -1, [planeZ](graphics::model_uniform_data& data) {
							data.use_clip_plane = 1;
							data.clip_equation.xyzw.z = 1.0f;
							data.clip_equation.xyzw.w = -planeZ;
						});
					dispatch.gf_deferred_lighting_end();
					dispatch.gf_deferred_lighting_finish();
					dispatch.gf_scene_texture_end();
					require(bridge.flip(&pixel), "Deferred clip-plane fixture did not present");
					checkPixel(pixel, clippedAway ? Pixel{0, 0, 0, 255} : Pixel{0, 186, 0, 255});
				}
			}
			// A stock projected box front face over a blue lit G-buffer
			// surface. Compare the exact depth/normal-dependent green mark
			// against the same box moved completely off the sampled pixel.
			{
				pointFixture = directionalFixture = coneFixture = tubeFixture = false;
				const float boxFace[][3]{{-.5f,-.5f,-.5f},{-.5f,.5f,-.5f},{.5f,-.5f,-.5f},{.5f,.5f,-.5f}};
				const std::uint32_t idx[]{0,1,2,2,1,3};
				vertex_layout layout;
				layout.add_vertex_component(vertex_format_data::POSITION3, sizeof(vec3d), 0);
				layout.add_vertex_component(vertex_format_data::MATRIX4, sizeof(matrix4), 0, 1, 1);
				indexed_vertex_source box;
				box.Vbuffer_handle = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Static, false);
				box.Ibuffer_handle = dispatch.gf_create_buffer(BufferType::Index, BufferUsageHint::Static, false);
				dispatch.gf_update_buffer_data(box.Vbuffer_handle, sizeof(boxFace), boxFace);
				dispatch.gf_update_buffer_data(box.Ibuffer_handle, sizeof(idx), idx);
				const auto instances = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
				const auto globals = dispatch.gf_create_buffer(BufferType::Uniform, BufferUsageHint::Streaming, false);
				const auto infoBuffer = dispatch.gf_create_buffer(BufferType::Uniform, BufferUsageHint::Streaming, false);
				graphics::decal_globals data{};
				for (auto* m : {&data.viewMatrix, &data.invViewMatrix, &data.projMatrix, &data.invProjMatrix}) {
					vm_matrix4_set_identity(m);
				}
				dispatch.gf_update_buffer_data(globals, sizeof(data), &data);
				decal_material material;
				material_set_decal(&material, greenBitmap, -1, -1);
				graphics::decal_info info{};
				info.diffuse_index = bm_get_array_index(greenBitmap);
				info.glow_index = info.normal_index = -1;
				info.diffuse_blend_mode = material.get_blend_mode(0) == ALPHA_BLEND_ADDITIVE;
				info.glow_blend_mode = material.get_blend_mode(2) == ALPHA_BLEND_ADDITIVE;
				dispatch.gf_update_buffer_data(infoBuffer, sizeof(info), &info);
				for (const bool visible : {false, true}) {
					dispatch.gf_scene_texture_begin();
					dispatch.gf_deferred_lighting_begin(true);
					drawStockModel(dispatch, blueBitmap, true, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false,
						[](model_material& model) { model.set_deferred_lighting(true); model.set_high_dynamic_range(true); });
					matrix4 transform;
					vm_matrix4_set_identity(&transform);
					transform.a1d[3] = transform.a1d[11] = 1.0f;
					transform.a1d[7] = 0.5f;
					transform.a1d[12] = visible ? -1.0f : 2.0f;
					transform.a1d[13] = 1.0f;
					transform.a1d[14] = -0.5f;
					dispatch.gf_update_buffer_data(instances, sizeof(transform), &transform);
					dispatch.gf_bind_uniform_buffer(uniform_block_type::DecalGlobals, 0, sizeof(data), globals);
					dispatch.gf_bind_uniform_buffer(uniform_block_type::DecalInfo, 0, sizeof(info), infoBuffer);
					dispatch.gf_start_decal_pass();
					dispatch.gf_render_decals(&material, PRIM_TYPE_TRIS, &layout, static_cast<int>(std::size(idx)), box, instances, 1);
					dispatch.gf_stop_decal_pass();
					dispatch.gf_deferred_lighting_end();
					dispatch.gf_deferred_lighting_finish();
					dispatch.gf_scene_texture_end();
					require(bridge.flip(&pixel), "Stock projected decal did not present");
					require((visible ? pixel[1] > 140 : pixel[1] == 0) && pixel[0] == 0,
						"Projected decal must affect only in-box G-buffer pixels");
				}
				for (const auto handle : {box.Vbuffer_handle, box.Ibuffer_handle, instances, globals, infoBuffer}) {
					dispatch.gf_delete_buffer(handle);
				}
			}
			// The stock cockpit override must suppress the actual full-scene
			// fog producer, not merely accept the callback.
			{
				struct RestoreFog {
					decltype(The_mission.flags) flags = The_mission.flags;
					int mode = Neb2_render_mode;
					std::array<float, 6> scalars{Neb2_fog_near_distance, Neb2_fog_1000m_visibility,
						Neb2_fog_skybox_clip_distance, Neb2_fog_clip_distance, Min_draw_distance, Max_draw_distance};
					std::array<ubyte, 3> color{Neb2_fog_color[0], Neb2_fog_color[1], Neb2_fog_color[2]};
					~RestoreFog() {
						The_mission.flags = flags;
						Neb2_render_mode = mode;
						Neb2_fog_near_distance = scalars[0];
						Neb2_fog_1000m_visibility = scalars[1];
						Neb2_fog_skybox_clip_distance = scalars[2];
						Neb2_fog_clip_distance = scalars[3];
						Min_draw_distance = scalars[4];
						Max_draw_distance = scalars[5];
						std::copy(color.begin(), color.end(), Neb2_fog_color);
					}
				} restoreFog;
				The_mission.flags.set(Mission::Mission_Flags::Fullneb);
				Neb2_render_mode = NEB2_RENDER_HTL;
				Neb2_fog_near_distance = 0;
				Neb2_fog_1000m_visibility = 0.000001f;
				Neb2_fog_skybox_clip_distance = Neb2_fog_clip_distance = Max_draw_distance = 1000.0f;
				Min_draw_distance = 1.0f;
				Neb2_fog_color[0] = Neb2_fog_color[2] = 0;
				Neb2_fog_color[1] = 255;
				for (bool suppress : {false, true}) {
					dispatch.gf_scene_texture_begin();
					dispatch.gf_set_clear_color(255, 0, 0);
					dispatch.gf_clear();
					dispatch.gf_override_fog(suppress);
					dispatch.gf_deferred_lighting_begin(true);
					dispatch.gf_deferred_lighting_end();
					dispatch.gf_deferred_lighting_finish();
					dispatch.gf_override_fog(false);
					dispatch.gf_scene_texture_end();
					require(bridge.flip(&pixel), "Stock full-nebula fog fixture did not present");
					checkPixel(pixel, suppress ? Pixel{255, 0, 0, 255} : Pixel{0, 255, 0, 255});
				}
			}
			// Effect 2 at timer zero is a pure backdrop read. The ordinary
			// effect copy is deliberately blue; the cloak must instead use
			// this frame's deferred composite, and discard must not leak it.
			{
				const auto cloakMaterial = [](model_material& model) {
					model.set_high_dynamic_range(true);
					model.set_animated_effect(2, 0.0f);
				};
				const auto cloakData = [](graphics::model_uniform_data& data) {
					data.effect_num = 2;
					data.anim_timer = 0.0f;
				};
				for (int stage = 0; stage != 3; ++stage) {
					const auto expected = stage == 2 ? Pixel{0, 255, 0, 255} : Pixel{255, 0, 0, 255};
					dispatch.gf_scene_texture_begin();
					dispatch.gf_set_clear_color(expected[0], expected[1], expected[2]);
					dispatch.gf_clear();
					dispatch.gf_deferred_lighting_begin(true);
					dispatch.gf_deferred_lighting_end();
					dispatch.gf_deferred_lighting_finish();
					dispatch.gf_set_clear_color(0, 0, 255);
					dispatch.gf_clear();
					dispatch.gf_copy_effect_texture(EffectSnapshotMode::Scene);
					drawStockModel(dispatch, greenBitmap, false, 0.5f, -1, ZBUFFER_TYPE_READ, ALPHA_BLEND_NONE,
						false, cloakMaterial, false, nullptr, -1, -1, -1, cloakData);
					dispatch.gf_scene_texture_end();
					if (stage == 0) {
						bridge.discardFrame();
					} else {
						require(bridge.flip(&pixel), "Stock animated cloak fixture did not present");
						checkPixel(pixel, expected);
					}
				}
				// A forward-only active scene has no resolved world composite.
				// It must not reuse the preceding green frame's backdrop.
				dispatch.gf_scene_texture_begin();
				dispatch.gf_set_clear_color(255, 0, 0);
				dispatch.gf_clear();
				drawStockModel(dispatch, greenBitmap, false, 0.5f, -1, ZBUFFER_TYPE_READ, ALPHA_BLEND_NONE,
					false, cloakMaterial, false, nullptr, -1, -1, -1, cloakData);
				dispatch.gf_scene_texture_end();
				require(bridge.flip(&pixel), "Forward-only stock cloak fallback did not present");
				checkPixel(pixel, {0, 0, 0, 255});

				// OpenGL's defined framebuffer fallback outside a scene is
				// transparent black; don't reuse the previous world image.
				dispatch.gf_set_clear_color(255, 0, 0);
				dispatch.gf_clear();
				drawStockModel(dispatch, greenBitmap, false, 0.5f, -1, ZBUFFER_TYPE_READ, ALPHA_BLEND_NONE,
					false, [](model_material& model) { model.set_animated_effect(2, 0.0f); },
					false, nullptr, -1, -1, -1, cloakData);
				require(bridge.flip(&pixel), "Stock cloak fallback did not present");
				checkPixel(pixel, {0, 0, 0, 255});
			}
			bm_release(normal);
			bm_release(spec);
			bm_release(ao);
			bm_release(emissive);
			pointFixture = false;
			directionalFixture = false;
			coneFixture = false;
			tubeFixture = false;
			deferredFixture = false;
		}

		{
			AlcubierreHullOptics optics{};
			optics.right = vmd_x_vector;
			optics.up = vmd_y_vector;
			optics.forward = vmd_z_vector;
			optics.box_min.xyz.x = optics.box_min.xyz.y = optics.box_min.xyz.z = -2;
			optics.box_max.xyz.x = optics.box_max.xyz.y = optics.box_max.xyz.z = 2;
			optics.any_image = true; // Some other lattice vertices may be valid.
			deferredFixture = true; // Private HDR scene, but do not enter G-buffer.
			for (const bool visible : {true, false}) {
				for (auto& sample : optics.samples) {
					sample.xyzw.w = visible ? 1.0f : 0.0f;
				}
				dispatch.gf_scene_texture_begin();
				dispatch.gf_set_clear_color(0, 0, 255);
				dispatch.gf_clear();
				drawStockModel(dispatch, greenBitmap, false, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE,
					false, [](model_material& m) { m.set_high_dynamic_range(true); }, false, &optics);
				dispatch.gf_scene_texture_end();
				require(bridge.flip(&pixel), "Private native hull optics fixture did not present");
				checkPixel(pixel, visible ? Pixel{0, 255, 0, 255} : Pixel{0, 0, 255, 255});
			}
			deferredFixture = false;

			Pixel sdrGreen{0, 128, 0, 255};
			const int sdrBitmap = bm_create(32, 1, 1, sdrGreen.data(), BMP_TEX_XPARENT);
			require(sdrBitmap >= 0, "Could not create encoded SDR hull input");
			for (const bool batched : {false, true}) {
				for (const bool visible : {true, false}) {
					for (auto& sample : optics.samples) {
						sample.xyzw.w = visible ? 1.0f : 0.0f;
					}
					dispatch.gf_scene_texture_begin();
					require(!High_dynamic_range, "SDR hull fixture did not bypass tone mapping");
					if (batched) {
						matrix4 transform;
						vm_matrix4_set_identity(&transform);
						transform.a1d[15] = 0; // Stock batch visibility marker.
						dispatch.gf_update_transform_buffer(&transform, sizeof(transform));
					}
					dispatch.gf_set_clear_color(0, 0, 255);
					dispatch.gf_clear();
					drawStockModel(dispatch, sdrBitmap, false, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE,
						false, {}, batched, &optics);
					dispatch.gf_scene_texture_end();
					require(bridge.flip(&pixel), "Private native SDR hull optics fixture did not present");
					// A midtone detects accidental HDR linearization; green 255 would not.
					checkPixel(pixel, visible ? Pixel{0, 128, 0, 255} : Pixel{0, 0, 255, 255});
				}
			}
			bm_release(sdrBitmap);
		}

		{
			graphics::util::UniformBufferManager ring;
			for (int frame = 0; frame < 5; ++frame) {
				dispatch.gf_clear();
				// Grow on a live recording once, then wrap the stock three
				// ring segments with the same fence-before-flip order.
				ring.getUniformBuffer(uniform_block_type::Matrices, frame == 1 ? 64 : 1, 256);
				ring.onFrameEnd();
				require(bridge.flip(&pixel), "Stock uniform ring failed to retire a DX12 frame");
			}
		}

		checkVfsBitmaps(bridge, dispatch);
		checkCurrentBitmapBlob(bridge, dispatch);

		{
			struct ShieldVertex { float position[3], normal[3]; };
			vertex_layout layout;
			layout.add_vertex_component(vertex_format_data::POSITION3, sizeof(ShieldVertex), offsetof(ShieldVertex, position));
			layout.add_vertex_component(vertex_format_data::NORMAL, sizeof(ShieldVertex), offsetof(ShieldVertex, normal));
			shield_material impact;
			impact.set_texture_map(TM_BASE_TYPE, greenBitmap);
			impact.set_color(255, 255, 255, 255);
			impact.set_impact_radius(2.0f);
			impact.set_cull_mode(false);
			impact.set_depth_mode(ZBUFFER_TYPE_READ);
			impact.set_blend_mode(ALPHA_BLEND_ALPHA_BLEND_ALPHA);
			auto basis = vmd_identity_matrix;
			auto hit = vmd_zero_vector;
			impact.set_impact_transform(basis, hit);
			for (int test = 0; test != 3; ++test) {
				const float facing = test == 1 ? -1.0f : 1.0f;
				const ShieldVertex tri[]{
					{{-1, 1, 0.5f}, {0, 0, facing}}, {{0, 1, 0.5f}, {0, 0, facing}},
					{{-1, 0, 0.5f}, {0, 0, facing}},
				};
				const auto vertices = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
				dispatch.gf_update_buffer_data(vertices, sizeof(tri), tri);
				dispatch.gf_scene_texture_begin();
				dispatch.gf_set_clear_color(255, 0, 0);
				dispatch.gf_clear();
				if (test == 2) {
					drawStockModel(dispatch, blueBitmap, false, -0.5f);
				}
				dispatch.gf_render_shield_impact(&impact, PRIM_TYPE_TRIS, &layout, vertices, 3);
				dispatch.gf_delete_buffer(vertices);
				dispatch.gf_scene_texture_end();
				require(bridge.flip(&pixel), "Stock shield impact fixture did not present");
				checkPixel(pixel, test == 0 ? Pixel{0, 255, 0, 255} :
					(test == 1 ? Pixel{255, 0, 0, 255} : Pixel{0, 0, 255, 255}));
			}
		}

		const int rtWidth = 8, rtHeight = 6;
		const auto rt = bm_make_render_target(rtWidth, rtHeight,
			BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_RENDER_TARGET_DEPTH_ATTACHMENT);
		require(rt >= 0 && !bm_set_render_target(rt, 3) && dispatch.rendering_to_texture == -1,
			"Unsupported bitmap face changed the render target");
		require(bm_set_render_target(rt) && dispatch.max_w == rtWidth && dispatch.max_h == rtHeight,
			"Stock dynamic bitmap target did not install its logical size");
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		// bm_set_render_target installed the stock Y-up RTT projection.
		// Under the stock positive-height RTT viewport, logical y=[0,3)
		// draws to rows [0,2); clip away row 0 independently of the viewport.
		dispatch.gf_set_viewport(0, 0, rtWidth, 4);
		dispatch.gf_set_clip(0, 1, rtWidth, 1, GR_RESIZE_NONE);
		drawStockBitmap(dispatch, greenBitmap, false, {0, 0, float(rtWidth), 3});
		require(bm_set_render_target(-1) && dispatch.max_w == static_cast<int>(props.width) &&
			dispatch.max_h == static_cast<int>(props.height),
			"Closing the bitmap target did not restore window dimensions");
		// Use the real window projection installed by bmpman, ordinary
		// texture coordinates, and exact target row centers. The first
		// sampled frame shares the command list with the write.
		const auto sampleRow = [&](int row, const Pixel& expected, bool release) {
			const auto v = (float(row) + 0.5f) / rtHeight;
			drawStockBitmap(dispatch, rt, false, {0, 0, 32, 32, v, v});
			if (release) {
				bm_release(rt, 1);
			}
			require(bridge.flip(&pixel), "Bitmap target did not sample through the stock primitive path");
			checkPixel(pixel, expected);
		};
		sampleRow(1, {0, 255, 0, 255}, false);
		sampleRow(0, {255, 0, 0, 255}, false);
		sampleRow(4, {255, 0, 0, 255}, true);
		vm_matrix4_set_identity(&gr_projection_matrix);

		dispatch.gf_zbuffer_clear(TRUE);
		drawStockModel(dispatch, greenBitmap, false, -0.5f);
		drawStockModel(dispatch, blueBitmap, false, 0.5f, -1, ZBUFFER_TYPE_READ);
		drawStockModel(dispatch, translucentBitmap, false, 0.5f, -1, ZBUFFER_TYPE_NONE, ALPHA_BLEND_PREMULTIPLIED);
		require(bridge.flip(&pixel), "Stock forward model depth/blend fixture did not present");
		checkPixel(pixel, {0, 127, 128, 255});

		// The world model would block a farther cockpit model if the
		// scope reused world depth. Once the scope closes, the original
		// near depth must still prevent a further world draw.
		require(dispatch.gf_post_process_save_zbuffer && dispatch.gf_post_process_restore_zbuffer,
			"Native scene does not expose stock cockpit depth callbacks");
		dispatch.gf_scene_texture_begin();
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		drawStockModel(dispatch, greenBitmap, false, -0.5f);
		dispatch.gf_post_process_save_zbuffer();
		drawStockModel(dispatch, blueBitmap, false, 0.5f);
		dispatch.gf_post_process_restore_zbuffer();
		drawStockModel(dispatch, greenBitmap, false, 0.0f, -1, ZBUFFER_TYPE_READ);
		dispatch.gf_scene_texture_end();
		require(bridge.flip(&pixel), "Stock cockpit depth fixture did not present");
		checkPixel(pixel, {0, 0, 255, 255});

		for (const bool wire : {false, true}) {
			dispatch.gf_set_clear_color(255, 0, 0);
			dispatch.gf_clear();
			drawStockModel(dispatch, greenBitmap, false, -0.5f, -1, ZBUFFER_TYPE_NONE, ALPHA_BLEND_NONE, false,
				[wire](model_material& state) {
					state.set_fill_mode(wire ? GR_FILL_MODE_WIRE : GR_FILL_MODE_SOLID);
					state.set_depth_bias(-1);
				});
			require(bridge.flip(&pixel, {16, 16}), "Native stock model raster fixture did not present");
			checkPixel(pixel, wire ? Pixel{255, 0, 0, 255} : Pixel{0, 255, 0, 255});
		}

		for (const float z : {-0.5f, 0.5f}) {
			drawStockModel(dispatch, greenBitmap, false, z, -1, ZBUFFER_TYPE_NONE, ALPHA_BLEND_NONE, true);
			require(bridge.flip(&pixel), "Stock forward fog fixture did not present");
			checkPixel(pixel, z < 0 ? Pixel{0, 255, 0, 255} : Pixel{191, 64, 0, 255});
		}

		for (const bool clearStencil : {false, true}) {
			dispatch.gf_set_clear_color(255, 0, 0);
			dispatch.gf_clear();
			dispatch.gf_stencil_clear();
			require(dispatch.gf_stencil_set(GR_STENCIL_WRITE) == GR_STENCIL_NONE &&
				dispatch.gf_set_color_buffer(0) == 1, "Stock stencil/color callbacks did not report previous state");
			drawStockOverlay(dispatch, {0, 255, 0, 255}, false);
			if (clearStencil) {
				dispatch.gf_stencil_clear();
			}
			require(dispatch.gf_set_color_buffer(1) == 0 &&
				dispatch.gf_stencil_set(GR_STENCIL_READ) == GR_STENCIL_WRITE,
				"Stock stencil/color callbacks did not retain output state");
			drawStockOverlay(dispatch, {0, 0, 255, 255}, false);
			dispatch.gf_stencil_set(GR_STENCIL_NONE);
			require(bridge.flip(&pixel), "Stock stencil/color fixture did not present");
			checkPixel(pixel, clearStencil ? Pixel{0, 0, 255, 255} : Pixel{255, 0, 0, 255});
		}

		for (const int readRef : {1, 3}) {
			dispatch.gf_set_clear_color(255, 0, 0);
			dispatch.gf_clear();
			dispatch.gf_stencil_clear();
			dispatch.gf_stencil_set(GR_STENCIL_READ);
			drawStockModel(dispatch, greenBitmap, false, 0.5f, -1, ZBUFFER_TYPE_NONE, ALPHA_BLEND_NONE, false,
				[](model_material& state) {
					state.set_stencil_test(true);
					state.set_stencil_func(ComparisionFunction::Always, 3, 0xff);
					state.set_stencil_mask(0xff);
					state.set_stencil_op(StencilOperation::Keep, StencilOperation::Keep, StencilOperation::Replace);
					state.set_color_mask(false, false, false, false);
				});
			drawStockModel(dispatch, blueBitmap, false, 0.5f, -1, ZBUFFER_TYPE_NONE, ALPHA_BLEND_NONE, false,
				[readRef](model_material& state) {
					state.set_stencil_test(true);
					state.set_stencil_func(ComparisionFunction::Equal, readRef, 0xff);
					state.set_stencil_mask(0);
				});
			dispatch.gf_clear_states();
			require(bridge.flip(&pixel), "Stock explicit model stencil fixture did not present");
			checkPixel(pixel, readRef == 3 ? Pixel{0, 0, 255, 255} : Pixel{255, 0, 0, 255});
		}

		drawStockSprite(dispatch, greenBitmap);
		require(bridge.flip(&pixel), "Stock batched sprite fixture did not present");
		checkPixel(pixel, {0, 255, 0, 255});

		dispatch.gf_set_line_width(2.0f);
		require(GR_CURRENT_LINE_WIDTH == 2.0f, "Stock line width did not reach shared path state");
		gr_model_view_matrix.a1d[0] = gr_model_view_matrix.a1d[5] = gr_model_view_matrix.a1d[10] = 0.5f;
		gr_model_view_matrix.a1d[12] = -1;
		gr_model_view_matrix.a1d[13] = 1;
		material sphere;
		sphere.set_cull_mode(false);
		sphere.set_color(0, 255, 0, 255);
		sphere.set_depth_mode(ZBUFFER_TYPE_NONE);
		dispatch.gf_sphere(&sphere, 0.5f);
		require(bridge.flip(&pixel), "Stock unit sphere fixture did not present");
		checkPixel(pixel, {0, 255, 0, 255});
		vm_matrix4_set_identity(&gr_model_view_matrix);

		for (const bool includeOrigin : {false, true}) {
			dispatch.gf_reset_clip();
			dispatch.gf_set_clear_color(255, 0, 0);
			dispatch.gf_clear();
			dispatch.gf_set_clip(includeOrigin ? 0 : 8, 0, 16, 16, GR_RESIZE_NONE);
			drawStockRocket(dispatch, greenBitmap);
			require(bridge.flip(&pixel), "Stock Rocket UI fixture did not present");
			checkPixel(pixel, includeOrigin ? Pixel{0, 255, 0, 255} : Pixel{255, 0, 0, 255});
		}
		dispatch.gf_reset_clip();
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		gr_imgui_begin_frame();
		ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2(48, 48), IM_COL32(0, 255, 0, 255));
		gr_imgui_end_frame();
		require(bridge.flip(&pixel, {4, 4}), "Native ImGui overlay did not present");
		checkPixel(pixel, {0, 255, 0, 255});
		checkStreamedMovie(bridge, dispatch);

		// The real shared path renderer submits a concave stencil fill.
		// Its software scissor supersedes an empty shared graphics clip.
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		dispatch.gf_set_clip(0, 0, 0, 0, GR_RESIZE_NONE);
		auto* path = graphics::paths::PathRenderer::instance();
		require(path != nullptr, "Private startup omitted the stock path renderer");
		color fill{};
		gr_init_color(&fill, 0, 255, 0);
		path->beginFrame();
		path->setFillColor(&fill);
		path->beginPath();
		path->moveTo(0, 0); path->lineTo(40, 0); path->lineTo(40, 12);
		path->lineTo(12, 12); path->lineTo(12, 40); path->lineTo(0, 40);
		path->closePath();
		path->fill();
		path->endFrame();
		require(bridge.flip(&pixel, {3, 3}), "Stock NanoVG path did not present");
		checkPixel(pixel, {0, 255, 0, 255});
		dispatch.gf_reset_clip();

		// The real gameplay call order clears before it declares a scene.
		// That clear must not open a menu pass that blocks scene geometry.
		dispatch.gf_setup_frame();
		dispatch.gf_set_clear_color(0, 0, 255);
		dispatch.gf_clear();
		dispatch.gf_zbuffer_clear(TRUE);
		dispatch.gf_scene_texture_begin();
		dispatch.gf_copy_effect_texture(EffectSnapshotMode::Scene);
		dispatch.gf_copy_effect_texture(EffectSnapshotMode::LensRefresh);
		dispatch.gf_scene_texture_end();
		drawStockOverlay(dispatch, {0, 255, 0, 128}, true, -0.5f);
		require(bridge.flip(&pixel), "Stock scene and HUD did not present through the bridge");
		checkPixel(pixel, {0, 128, 127, 255});

		// Ordinary distortion samples its own pre-distortion scene, not
		// the current writable target or the separate Alcubierre lens source.
		dispatch.gf_scene_texture_begin();
		dispatch.gf_set_clear_color(0, 0, 255);
		dispatch.gf_clear();
		dispatch.gf_copy_effect_texture(EffectSnapshotMode::Scene);
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		Pixel white{255, 255, 255, 255};
		const auto distortionBitmap = bm_create(32, 1, 1, white.data(), BMP_TEX_XPARENT);
		require(distortionBitmap >= 0, "Could not create the stock distortion texture");
		struct DistortionVertex { float xyz[3]; std::uint8_t rgba[4]; float uv[4]; };
		const DistortionVertex distortionVertices[] = {
			{{-1,1,0}, {255,255,255,255}, {0.5f,0.5f,0,1}},
			{{0,1,0}, {255,255,255,255}, {0.5f,0.5f,0,1}},
			{{-1,0,0}, {255,255,255,255}, {0.5f,0.5f,0,1}},
		};
		vertex_layout distortionLayout;
		distortionLayout.add_vertex_component(vertex_format_data::POSITION3, sizeof(DistortionVertex), offsetof(DistortionVertex, xyz));
		distortionLayout.add_vertex_component(vertex_format_data::COLOR4, sizeof(DistortionVertex), offsetof(DistortionVertex, rgba));
		distortionLayout.add_vertex_component(vertex_format_data::TEX_COORD4, sizeof(DistortionVertex), offsetof(DistortionVertex, uv));
		const auto distortionBuffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
		dispatch.gf_update_buffer_data(distortionBuffer, sizeof(distortionVertices), distortionVertices);
		distortion_material ordinary;
		material_set_distortion(&ordinary, distortionBitmap, false);
		dispatch.gf_render_primitives_distortion(&ordinary, PRIM_TYPE_TRIS, &distortionLayout, 0, 3, distortionBuffer);
		dispatch.gf_delete_buffer(distortionBuffer);
		bm_release(distortionBitmap);
		dispatch.gf_scene_texture_end();
		require(bridge.flip(&pixel), "Native ordinary distortion fixture did not present");
		checkPixel(pixel, {0, 0, 255, 255});

		{
			struct RestoreDrawDistance {
				float nearZ = Min_draw_distance, farZ = Max_draw_distance;
				~RestoreDrawDistance() { Min_draw_distance = nearZ; Max_draw_distance = farZ; }
			} restoreDistances;
			Min_draw_distance = 1;
			Max_draw_distance = 1000;
			struct ParticleVertex { float xyz[3]; std::uint8_t rgba[4]; float uv[4]; float radius; };
			const ParticleVertex vertices[] = {
				{{-1,1,0}, {255,255,255,255}, {0.5f,0.5f,0,1}, 0.05f},
				{{0,1,0}, {255,255,255,255}, {0.5f,0.5f,0,1}, 0.05f},
				{{-1,0,0}, {255,255,255,255}, {0.5f,0.5f,0,1}, 0.05f},
			};
			vertex_layout layout;
			layout.add_vertex_component(vertex_format_data::POSITION3, sizeof(ParticleVertex), offsetof(ParticleVertex, xyz));
			layout.add_vertex_component(vertex_format_data::COLOR4, sizeof(ParticleVertex), offsetof(ParticleVertex, rgba));
			layout.add_vertex_component(vertex_format_data::TEX_COORD4, sizeof(ParticleVertex), offsetof(ParticleVertex, uv));
			layout.add_vertex_component(vertex_format_data::RADIUS, sizeof(ParticleVertex), offsetof(ParticleVertex, radius));
			const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
			dispatch.gf_update_buffer_data(buffer, sizeof(vertices), vertices);
			particle_material particle;
			material_set_unlit_volume(&particle, greenBitmap, false);
			particle.set_blend_mode(ALPHA_BLEND_ALPHA_BLEND_ALPHA);
			for (const bool occluded : {false, true}) {
				dispatch.gf_scene_texture_begin();
				dispatch.gf_set_clear_color(0, 0, 255);
				dispatch.gf_clear();
				if (occluded) {
					drawStockModel(dispatch, blueBitmap, false, -0.9f);
				}
				dispatch.gf_render_primitives_particle(&particle, PRIM_TYPE_TRIS, &layout, 0, 3, buffer);
				dispatch.gf_scene_texture_end();
				require(bridge.flip(&pixel), "Native soft particle fixture did not present");
				checkPixel(pixel, occluded ? Pixel{0, 0, 255, 255} : Pixel{0, 255, 0, 255});
			}
			dispatch.gf_delete_buffer(buffer);
		}

		// Exercise the opt-in production pass-0 shader and its stock
		// geometry/descriptor path without claiming an optical pixel test.
		dispatch.gf_scene_texture_begin();
		dispatch.gf_set_clear_color(0, 0, 255);
		dispatch.gf_clear();
		dispatch.gf_set_viewport(0, 0, dispatch.max_w, dispatch.max_h);
		AlcubierreBubbleView bubble{};
		bubble.anchor.xyz.x = 10000.0f; // Offscreen, so the scene remains unchanged.
		bubble.heading = bubble.view_z = vmd_z_vector;
		bubble.right = bubble.view_x = vmd_x_vector;
		bubble.up = bubble.view_y = vmd_y_vector;
		bubble.depth_plane = 2;
		gr_projection_matrix = {};
		gr_projection_matrix.a1d[0] = gr_projection_matrix.a1d[5] = 1;
		gr_projection_matrix.a1d[10] = -1.002002f;
		gr_projection_matrix.a1d[11] = -1;
		gr_projection_matrix.a1d[14] = -0.2002002f;
		auto drawLens = dispatch.gf_render_primitives_distortion;
		auto copyEffect = dispatch.gf_copy_effect_texture;
		enum class LensEvent { Scene, FarTile, Refresh, NearTile };
		std::vector<LensEvent> lensEvents;
		dispatch.gf_copy_effect_texture = [&](EffectSnapshotMode mode) {
			lensEvents.push_back(mode == EffectSnapshotMode::Scene ? LensEvent::Scene : LensEvent::Refresh);
			copyEffect(mode);
		};
		dispatch.gf_render_primitives_distortion = [&](distortion_material* material, primitive_type type,
			vertex_layout* layout, int first, int count, gr_buffer_handle handle) {
			require(material && material->get_lens_pass() == 0, "Private lens queue dispatched a non-direct lens");
			const auto* view = material->get_warp_bubble();
			require(view && (view->depth_plane == 2.0f || view->depth_plane == 5.0f),
				"Private lens queue dispatched an unexpected bubble");
			lensEvents.push_back(view->depth_plane == 5.0f ? LensEvent::FarTile : LensEvent::NearTile);
			drawLens(material, type, layout, first, count, handle);
		};
		// Submit near first, against the required compositing order.
		batching_add_warp_bubble(greenBitmap, 1, bubble);
		auto farther = bubble;
		farther.depth_plane = 5.0f;
		batching_add_warp_bubble(greenBitmap, 2, farther);
		require(batching_warp_bubbles_queued(), "Private lens path did not admit a stock bubble");
		batching_render_all(false);
		dispatch.gf_copy_effect_texture(EffectSnapshotMode::Scene);
		batching_render_all(true);
		// Tile count can vary, but the ordinary capture must precede all far
		// tiles, and exactly one lens refresh must separate the two groups.
		const auto refresh = std::find(lensEvents.begin(), lensEvents.end(), LensEvent::Refresh);
		require(lensEvents.size() >= 4 && lensEvents.front() == LensEvent::Scene &&
			refresh != lensEvents.end() && refresh > lensEvents.begin() + 1 && refresh + 1 != lensEvents.end() &&
			std::all_of(lensEvents.begin() + 1, refresh, [](LensEvent event) { return event == LensEvent::FarTile; }) &&
			std::all_of(refresh + 1, lensEvents.end(), [](LensEvent event) { return event == LensEvent::NearTile; }),
			"Stock queue did not capture, draw far, refresh once, then draw near");
		dispatch.gf_render_primitives_distortion = std::move(drawLens);
		dispatch.gf_copy_effect_texture = std::move(copyEffect);
		dispatch.gf_scene_texture_end();
		require(bridge.flip(&pixel), "Opt-in stock direct lens fixture did not present");
		checkPixel(pixel, {0, 0, 255, 255});

		// Isolate a positive optical contribution from queue ordering: a
		// stationary field covers the center ray. Record a red snapshot,
		// then make the destination blue without touching its depth. The
		// production pass must sample the frozen snapshot and make covered
		// rays red again. No output leaves blue; missing input samples black.
		// With zero peak speed the momentum and frequency do not change, so
		// uniform source color has a predictable result without lens simulation.
		struct RestoreCounter {
			int previous;
			~RestoreCounter() { Framecount = previous; }
		} restoreCounter{Framecount};
		auto onAxis = bubble;
		onAxis.anchor = vmd_zero_vector;
		onAxis.anchor.xyz.z = 8;
		onAxis.radius = 2;
		int width = 0, height = 0;
		require(SDL_GetWindowSizeInPixels(startup->viewport().toSDLWindow(), &width, &height) &&
			width >= 8 && height >= 8, "Could not locate the optical reference sample");
		const float carrier[][4]{{1,0,0,-1}, {0,0,0,-1}, {0,1,0,-1}, {1,0,0,-1}, {0,1,0,-1}, {1,1,0,-1}};
		vertex_layout entryQuadLayout;
		entryQuadLayout.add_vertex_component(vertex_format_data::TEX_COORD4, sizeof(carrier[0]), 0);
		const auto entryQuad = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Static, false);
		dispatch.gf_update_buffer_data(entryQuad, sizeof(carrier), carrier);
		auto offscreen = bubble;
		offscreen.radius = 2;
		for (int opticalCase = 0; opticalCase < 8; ++opticalCase) {
			const bool staleMap = opticalCase == 7;
			const bool useLens = opticalCase != 0 && !staleMap;
			auto field = onAxis;
			if (opticalCase >= 2) {
				field.anchor.xyz.y = 2; // Mirrored entry-map texel is outside this shifted sphere.
			}
			++Framecount;
			dispatch.gf_scene_texture_begin();
			dispatch.gf_set_clear_color(255, 0, 0);
			dispatch.gf_clear();
			dispatch.gf_set_viewport(0, 0, dispatch.max_w, dispatch.max_h);
			if (useLens) {
				batching_add_warp_bubble(greenBitmap, 3, field);
			}
			require(batching_warp_bubbles_queued() == useLens,
				"Unexpected stock queue state for the on-axis reference");
			batching_render_all(false);
			if (opticalCase >= 2 && !staleMap) {
				// Preserve independent maps through the initial and subsequent
				// lens source captures. Slot 1's offscreen field always misses.
				distortion_material entry;
				material_set_distortion(&entry, greenBitmap, false);
				entry.set_warp_bubble(batching_get_warp_bubble_view(0));
				require(dispatch.gf_alcubierre_prepare_entry(0, &entry, &entryQuadLayout, entryQuad),
					"Native phase-0 entry map was not recorded");
				entry.set_warp_bubble(&offscreen);
				require(dispatch.gf_alcubierre_prepare_entry(1, &entry, &entryQuadLayout, entryQuad),
					"Second native entry map was not recorded");
			}
			dispatch.gf_copy_effect_texture(EffectSnapshotMode::Scene);
			if (opticalCase >= 2 && !staleMap) {
				dispatch.gf_copy_effect_texture(EffectSnapshotMode::LensRefresh);
			}
			dispatch.gf_set_clear_color(0, 0, 255);
			dispatch.gf_clear();
			batching_render_all(true);
			if (opticalCase >= 2) {
				struct LayerVertex { float xyz[3]; std::uint8_t rgba[4]; float uv[4]; };
				const float depth = opticalCase >= 4 ? 8.0f : 4.0f;
				const auto vertex = [depth](float x, float y) -> LayerVertex {
					return {{x,y + depth * 0.25f,-depth}, {255,255,255,255}, {0.5f,0.5f,0,1}};
				};
				const LayerVertex quad[]{vertex(-1,1), vertex(1,1), vertex(-1,-1),
					vertex(-1,-1), vertex(1,1), vertex(1,-1)};
				vertex_layout layout;
				layout.add_vertex_component(vertex_format_data::POSITION3, sizeof(LayerVertex), offsetof(LayerVertex, xyz));
				layout.add_vertex_component(vertex_format_data::COLOR4, sizeof(LayerVertex), offsetof(LayerVertex, rgba));
				layout.add_vertex_component(vertex_format_data::TEX_COORD4, sizeof(LayerVertex), offsetof(LayerVertex, uv));
				const auto vb = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
				dispatch.gf_update_buffer_data(vb, sizeof(quad), quad);
				batched_bitmap_material layer;
				material_set_batched_opaque_bitmap(&layer, greenBitmap, 1.0f);
				layer.set_depth_mode(ZBUFFER_TYPE_NONE);
				layer.set_layer_filter(opticalCase == 3 || opticalCase == 6 ? 2 : 1,
					gr_alcubierre_native_entry_token(opticalCase >= 5 ? 1 : 0));
				bool rejected = false;
				try {
					dispatch.gf_render_primitives_batched(&layer, PRIM_TYPE_TRIS, &layout, 0, 6, vb);
				} catch (const std::invalid_argument&) {
					if (!staleMap) {
						throw;
					}
					rejected = true;
				}
				dispatch.gf_delete_buffer(vb);
				require(rejected == staleMap, "Native split draw accepted a previous-frame entry map");
			}
			dispatch.gf_scene_texture_end();
			const auto readY = opticalCase >= 2 ? height * 3 / 8 : height / 2;
			require(bridge.flip(&pixel, {static_cast<UINT>(width / 2), static_cast<UINT>(readY)}),
				"On-axis direct lens reference did not present");
			const bool greenSplit = opticalCase == 3 || opticalCase == 4 || opticalCase == 6;
			checkPixel(pixel, greenSplit ? Pixel{0, 255, 0, 255} :
				useLens ? Pixel{255, 0, 0, 255} : Pixel{0, 0, 255, 255});
		}
		dispatch.gf_delete_buffer(entryQuad);

		for (const bool failSecondEntry : {false, true}) {
			++Framecount;
			dispatch.gf_scene_texture_begin();
			dispatch.gf_set_clear_color(0, 0, 255);
			dispatch.gf_clear();
			dispatch.gf_set_viewport(0, 0, dispatch.max_w, dispatch.max_h);
			auto nearField = onAxis;
			auto farField = onAxis;
			farField.anchor.xyz.x = 0.5f;
			farField.anchor.xyz.z = 9.0f;
			farField.depth_plane = 3.0f;
			batching_add_warp_bubble(greenBitmap, 11, nearField);
			batching_add_warp_bubble(greenBitmap, 12, farField);
			const auto vertex = [](float x, float y, float depth) {
				batch_vertex out{};
				out.position.xyz.x = x;
				out.position.xyz.y = y;
				out.position.xyz.z = -depth;
				out.tex_coord = vm_vec4_new(0.5f, 0.5f, 0.0f, 1.0f);
				out.r = out.g = out.b = out.a = 255;
				return out;
			};
			for (const int transit : {11, 12}) {
				auto* batch = batching_find_batch(greenBitmap, batch_info::FLAT_OPAQUE, PRIM_TYPE_TRIS,
					false, -1, batch_layer{2, transit});
				auto a = vertex(-1, -1, 4);
				auto b = vertex(1, -1, 8);
				auto c = vertex(0, 1, 8);
				batch->add_triangle(&a, &b, &c);
			}

			auto prepareEntry = dispatch.gf_alcubierre_prepare_entry;
			auto renderSprite = dispatch.gf_render_primitives_batched;
			int phase = 0;
			std::vector<int> entryWrites;
			std::vector<std::array<int, 3>> draws; // phase, filter, slot token
			dispatch.gf_alcubierre_prepare_entry = [&](int slot, distortion_material* material,
				vertex_layout* layout, gr_buffer_handle handle) {
				require(phase == 0 && material && material->get_warp_bubble(),
					"Stock batcher prepared an entry map outside phase 0");
				entryWrites.push_back(slot);
				return !(failSecondEntry && slot == 1) && prepareEntry(slot, material, layout, handle);
			};
			dispatch.gf_render_primitives_batched = [&](batched_bitmap_material* material, primitive_type type,
				vertex_layout* layout, int first, int count, gr_buffer_handle handle) {
				require(count == 3, "Stock straddler geometry was duplicated");
				draws.push_back({phase, material->get_layer_filter(), material->get_layer_map()});
				renderSprite(material, type, layout, first, count, handle);
			};
			batching_render_all(false);
			dispatch.gf_copy_effect_texture(EffectSnapshotMode::Scene);
			phase = 2;
			batching_render_all(true);
			dispatch.gf_alcubierre_prepare_entry = std::move(prepareEntry);
			dispatch.gf_render_primitives_batched = std::move(renderSprite);
			const auto slot0 = gr_alcubierre_native_entry_token(0);
			const auto slot1 = gr_alcubierre_native_entry_token(1);
			const std::vector<std::array<int, 3>> expected = failSecondEntry
				? std::vector<std::array<int, 3>>{{0, 1, slot0}, {0, 0, -1}, {2, 2, slot0}}
				: std::vector<std::array<int, 3>>{{0, 1, slot0}, {0, 1, slot1}, {2, 2, slot0}, {2, 2, slot1}};
			require(entryWrites == std::vector<int>{0, 1} && draws == expected,
				"Stock straddlers did not split once per field, or retry whole after its own entry failed");
			dispatch.gf_scene_texture_end();
			require(bridge.flip(), "Stock straddler queue fixture did not present");
		}
		vm_matrix4_set_identity(&gr_projection_matrix);

		for (const auto quality : {AntiAliasMode::FXAA_Low, AntiAliasMode::FXAA_Medium, AntiAliasMode::FXAA_High}) {
			aaFixture = quality;
			for (const bool hud : {false, true}) {
				dispatch.gf_setup_frame();
				dispatch.gf_scene_texture_begin();
				dispatch.gf_set_clear_color(124, 46, 28);
				dispatch.gf_clear();
				dispatch.gf_scene_texture_end();
				if (hud) {
					drawStockOverlay(dispatch, {8, 220, 38, 255}, false);
				}
				require(bridge.flip(&pixel), "Stock SDR FXAA fixture did not present");
				checkPixel(pixel, hud ? Pixel{8, 220, 38, 255} : Pixel{124, 46, 28, 255});
			}
		}
		aaFixture = AntiAliasMode::None;

		// A lower-half OpenGL viewport must not affect the first D3D pixel.
		const int half = dispatch.max_h / 2;
		dispatch.gf_setup_frame();
		dispatch.gf_set_clear_color(255, 0, 0);
		dispatch.gf_clear();
		dispatch.gf_set_viewport(0, 0, dispatch.max_w, half);
		drawStockOverlay(dispatch, {0, 255, 0, 255}, false);
		require(bridge.flip(&pixel), "Lower-half viewport frame did not present");
		checkPixel(pixel, {255, 0, 0, 255});
		dispatch.gf_setup_frame();
		dispatch.gf_clear();
		dispatch.gf_set_viewport(0, dispatch.max_h - half, dispatch.max_w, half);
		drawStockOverlay(dispatch, {0, 255, 0, 255}, false);
		require(bridge.flip(&pixel), "Upper-half viewport frame did not present");
		checkPixel(pixel, {0, 255, 0, 255});

		// Stock briefing/techroom order: clear UI color, then g3 depth
		// before the preview projection is installed (no game scene).
		enum class PreviewClear { None, Disjoint, Same };
		const int halfWidth = dispatch.max_w / 2;
		for (const auto clear : {PreviewClear::None, PreviewClear::Disjoint, PreviewClear::Same}) {
			dispatch.gf_setup_frame();
			dispatch.gf_reset_clip();
			dispatch.gf_clear();
			dispatch.gf_set_clip(0, 0, halfWidth, half, GR_RESIZE_NONE);
			dispatch.gf_zbuffer_clear(TRUE);
			dispatch.gf_set_viewport(0, dispatch.max_h - half, halfWidth, half);
			drawStockModel(dispatch, greenBitmap, false, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false,
				[](model_material& material) { material.set_outline_thickness(15.0f); });
			if (clear != PreviewClear::None) {
				const int left = clear == PreviewClear::Same ? 0 : halfWidth;
				dispatch.gf_set_clip(left, 0, halfWidth, half, GR_RESIZE_NONE);
				dispatch.gf_zbuffer_clear(TRUE);
				dispatch.gf_set_clip(0, 0, halfWidth, half, GR_RESIZE_NONE);
			}
			drawStockModel(dispatch, blueBitmap, false, 0.5f);
			require(bridge.flip(&pixel), "Boxed menu preview did not present");
			checkPixel(pixel, clear == PreviewClear::Same ? Pixel{0, 0, 255, 255} : Pixel{0, 255, 0, 255});
		}
		const auto abandoned = bm_make_render_target(4, 4, BMP_FLAG_RENDER_TARGET_DYNAMIC);
		require(abandoned >= 0 && bm_set_render_target(abandoned), "Could not prepare target for owner teardown");
	}
	require(!os::getMainViewport() && !os::getSDLMainWindow(),
		"Private startup left stale OS viewport registration");
	require(!shadow_cascade_params_initialized() && !dispatch.gf_shadow_map_start && !dispatch.gf_shadow_map_end,
		"Private native startup left shared shadow storage or callbacks after teardown");
	require(dispatch.rendering_to_texture == -1 &&
		dispatch.max_w == static_cast<int>(props.width) && dispatch.max_h == static_cast<int>(props.height),
		"Private startup did not restore shared screen state with a target still bound");
	dispatch.gf_setup_frame();
	require(restored == 1, "Bridge did not restore the previous shared callback on teardown");
}

void runStockDesktopProfile(bool debug, ValidationQueue& diagnostics)
{
	FixtureImGuiContext imgui;
	struct RestoreDesktopInputs {
		SCP_vector<float> distances, smoothness;
		int cockpitCount, worldCount;
		bool postOverride;
		~RestoreDesktopInputs()
		{
			Shadow_distances = std::move(distances);
			Shadow_smoothness_factor = std::move(smoothness);
			Num_cockpit_shadow_cascades = cockpitCount;
			Num_shadow_cascades = worldCount;
			PostProcessing_override = postOverride;
		}
	} restore{std::move(Shadow_distances), std::move(Shadow_smoothness_factor),
		Num_cockpit_shadow_cascades, Num_shadow_cascades, PostProcessing_override};
	Shadow_distances = {200.0f};
	Shadow_smoothness_factor = {1.0f / 300.0f};
	Num_cockpit_shadow_cascades = 0;
	Num_shadow_cascades = 1;
	// Display enumeration requires SDL video, independently of prior suites.
	auto platform = std::make_unique<SDLGraphicsOperations>();
	const auto props = developmentWindowProperties();
	dx::EngineFrameBridge::Options options{};
	options.warp = true;
	options.debug = debug;
	options.imgui = true;
	options.stockDesktopProfile = true;
	options.stockSceneDeferredLights = true;
	options.stockShadowCaster = options.stockForwardCsm = options.stockDeferredDirectionalCsm = true;
	options.deferredAmbient = vmd_zero_vector;
	options.gamma = [] { return 1.0f; };
	options.toneMapping = [] { return std::optional{dx::EngineFrameBridge::ToneMapping{}}; };
	auto startup = dx::EngineStartup::bootstrapGameWindow(std::move(platform), props, options,
		static_cast<int>(props.width), static_cast<int>(props.height));
	auto& bridge = startup->frameBridge();
	attachValidationQueue(diagnostics, bridge.nativeDeviceForDiagnostics(), debug);
	const auto missing = dx::missingGameDispatch(gr_screen);
	if (!missing.empty()) {
		throw std::runtime_error(std::string("Stock desktop profile omitted ") + missing.front());
	}
	require(std::string_view(gr_render_api_name(gr_screen.mode)) == "Direct3D 12",
		"Private native startup did not identify the active renderer");
	require(gr_screen.gf_is_capable(gr_capability::CAPABILITY_DEFERRED_LIGHTING),
		"Stock desktop profile did not expose its deferred capability");
	require(gr_screen.gf_is_capable(gr_capability::CAPABILITY_SHADOWS),
		"Stock desktop profile did not expose native raster shadows");
	require(!gr_screen.gf_is_capable(gr_capability::CAPABILITY_RAYTRACED_SHADOWS),
		"Stock desktop profile exposed an unsupported shadow capability");

	Pixel green{0, 255, 0, 255}; // BGRA
	const auto bitmap = bm_create(32, 1, 1, green.data(), BMP_TEX_XPARENT);
	require(bitmap >= 0, "Could not create the stock-profile model bitmap");
	vm_matrix4_set_identity(&gr_projection_matrix);
	vm_matrix4_set_identity(&gr_model_view_matrix);
	light_reset();
	// A live stock override (used by the Lab) takes the forward path. Its
	// models must keep their local fog; the independent caster still exists.
	PostProcessing_override = true;
	gr_screen.gf_scene_texture_begin();
	require(!gr_screen.gf_is_capable(gr_capability::CAPABILITY_DEFERRED_LIGHTING) &&
		gr_screen.gf_is_capable(gr_capability::CAPABILITY_SHADOWS),
		"Forward override did not isolate the deferred capability from raster shadows");
	gr_screen.gf_deferred_lighting_begin(true);
	require(!Deferred_lighting && !High_dynamic_range, "Forward override still entered the shared HDR G-buffer");
	drawStockModel(gr_screen, bitmap, false, -0.5f);
	gr_screen.gf_deferred_lighting_msaa();
	gr_screen.gf_deferred_lighting_end();
	gr_screen.gf_deferred_lighting_finish();
	gr_screen.gf_scene_texture_end();
	Pixel pixel{};
	require(bridge.flip(&pixel), "Stock desktop forward override did not present");
	checkPixel(pixel, {0, 255, 0, 255});
	require(gr_screen.gf_is_capable(gr_capability::CAPABILITY_DEFERRED_LIGHTING),
		"Scene-local override outlived the forward frame");

	PostProcessing_override = false;
	gr_screen.gf_scene_texture_begin();
	gr_screen.gf_deferred_lighting_begin(true);
	require(Deferred_lighting, "Stock desktop profile did not enter the shared G-buffer pass");
	drawStockModel(gr_screen, bitmap, false, -0.5f, -1, ZBUFFER_TYPE_FULL, ALPHA_BLEND_NONE, false,
		[](model_material& material) {
			material.set_high_dynamic_range(true);
			material.set_deferred_lighting(true);
			material.set_outline_thickness(15.0f); // Geometry fallback without the thick-outline cap.
		});
	gr_screen.gf_deferred_lighting_msaa();
	gr_screen.gf_deferred_lighting_end();
	gr_screen.gf_deferred_lighting_finish();
	gr_screen.gf_scene_texture_end();
	require(bridge.flip(&pixel), "Stock desktop G-buffer and light-list path did not present");
	checkPixel(pixel, {0, 255, 0, 255});
	bm_release(bitmap);

	// Two stock cockpit displays can share one glow target. Closing the
	// mission must release it even though ordinary bm_release skips RTTs.
	const int cockpitTarget = bm_make_render_target(8, 8,
		BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_RENDER_TARGET_DEPTH_ATTACHMENT);
	require(cockpitTarget >= 0 && Player_displays.empty(), "Could not prepare a shared cockpit target");
	cockpit_display display{};
	display.background = display.foreground = -1;
	display.target = cockpitTarget;
	Player_displays = {display, display};
	ship_close_cockpit_displays(nullptr);
	require(Player_displays.empty() && !bm_is_valid(cockpitTarget),
		"Cockpit teardown leaked an owned shared render target");
}

void verifyStockEnvironment(dx::ViewportRenderer& viewport, dx::EngineBitmaps& bitmaps, const dx::FullscreenPass& copy)
{
	// Source: green only on +Y, and opposite colors in +Z's physical
	// top/bottom rows. All other faces stay black. Distinct channels
	// distinguish a face permutation from an inverted cube row.
	const auto flags = BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_CUBEMAP | BMP_FLAG_RENDER_TARGET_MIPMAP;
	const int source = bm_make_render_target(16, 16, flags);
	const int irradiance = bm_make_render_target(16, 16, flags);
	require(source >= 0 && irradiance >= 0, "Could not create linked stock IBL bitmap targets");
	dx::DeferredAmbientPass ambient(viewport.device().gpu.Get(), true);
	dx::SwapChain::Recording frame{};
	require(viewport.beginFrame(frame), "Could not acquire stock IBL verification frame");
	auto& upload = viewport.transientUpload();
	auto& descriptors = viewport.transientDescriptors();
	constexpr std::array<float, 4> Black{0, 0, 0, 1}, Green{0, 1, 0, 1}, Red{1, 0, 0, 1}, Blue{0, 0, 1, 1};
	for (int face = 0; face < 6; ++face) {
		const auto target = bitmaps.beginTarget(source, frame, upload, face);
		if (face == 4) {
			const D3D12_RECT top{0, 0, 16, 8}, bottom{0, 8, 16, 16};
			frame.commands->ClearRenderTargetView(target.rtv, Red.data(), 1, &top);
			frame.commands->ClearRenderTargetView(target.rtv, Blue.data(), 1, &bottom);
		} else {
			frame.commands->ClearRenderTargetView(target.rtv, (face == 2 ? Green : Black).data(), 0, nullptr);
		}
		bitmaps.endTarget(frame, descriptors, upload);
	}
	require(!bitmaps.hasIrradiance(source, irradiance, upload) &&
		bitmaps.generateIrradiance(source, irradiance, frame, descriptors, upload) &&
		bitmaps.hasIrradiance(source, irradiance, upload),
		"Stock bitmap irradiance did not publish a matching same-list IBL source");
	const auto& reflection = bitmaps.resolveCube(source, frame, upload);
	const auto& diffuse = bitmaps.resolveCube(irradiance, frame, upload);

	viewport.beginScene(true);
	viewport.beginDeferredGeometry(true);
	const auto outputs = viewport.deferredGeometryViews();
	const auto clear = [&](dx::SceneTargets::Color channel, const std::array<float, 4>& color, D3D12_RECT area) {
		frame.commands->ClearRenderTargetView(outputs.colors[static_cast<UINT>(channel)], color.data(), 1, &area);
	};
	const auto width = static_cast<LONG>(frame.width), height = static_cast<LONG>(frame.height);
	const std::array<std::array<float, 4>, 6> normals{{
		{0, 1, 0, 0.5f}, {0, -1, 0, 0.5f}, {0, 0.5f, 1, 0.5f},
		{0, -0.5f, 1, 0.5f}, {0, 0, 1, 0.98f}, {0, 0, 1, 0.98f},
	}};
	for (int i = 0; i < 6; ++i) {
		const LONG x = i % 2, y = i / 2;
		const D3D12_RECT area{x * width / 2, y * height / 3, (x + 1) * width / 2, (y + 1) * height / 3};
		const bool mirror = i >= 4;
		clear(dx::SceneTargets::Color::Scene, mirror ? Black : std::array<float, 4>{1, 1, 1, 1}, area);
		clear(dx::SceneTargets::Color::Normal, normals[i], area);
		clear(dx::SceneTargets::Color::Specular, mirror ?
			std::array<float, 4>{1, 1, 1, 0} : std::array<float, 4>{0, 0, 0, 0}, area);
		// Stock z-compress stores 0.01 for view-space z=-1. The mirror
		// cells use opposite eye directions and the unblurred +Z face.
		const float yPosition = !mirror ? 0.0f : (i == 4 ? 0.5f : -0.5f);
		clear(dx::SceneTargets::Color::Position, {0, yPosition, 0.01f, 1}, area);
	}
	const auto lighting = viewport.beginDeferredLighting();
	matrix4 cubeMatrix;
	vm_matrix4_set_identity(&cubeMatrix);
	const dx::DeferredEnvironment images{{reflection.resource(), reflection.describeCube()},
		{diffuse.resource(), diffuse.describeCube()}, cubeMatrix};
	ambient.draw(frame.commands, descriptors, upload, lighting, vmd_zero_vector, 0.1f, &images);
	viewport.finishDeferredLighting();
	viewport.endScene();
	viewport.beginComposition();
	viewport.compositeScene(copy, nullptr);
	viewport.endComposition(1.0f);
	dx::SwapChain::Screenshot screenshot{};
	require(viewport.present(false, nullptr, {}, &screenshot), "Stock cube and irradiance lighting frame did not present");
	require(screenshot.width == frame.width && screenshot.height == frame.height &&
		screenshot.rgba.size() == static_cast<std::size_t>(frame.width) * frame.height * 4,
		"Stock IBL frame readback dimensions disagree");
	const auto sample = [&](int cell, unsigned channel) {
		const auto x = frame.width * static_cast<UINT>(2 * (cell % 2) + 1) / 4;
		const auto y = frame.height * static_cast<UINT>(2 * (cell / 2) + 1) / 6;
		return screenshot.rgba[(static_cast<std::size_t>(y) * frame.width + x) * 4 + channel];
	};
	require(sample(0, 1) > sample(1, 1) + 50, "Stock diffuse IBL did not distinguish +Y and -Y irradiance faces");
	require(sample(2, 0) > sample(2, 2) + 25 && sample(3, 2) > sample(3, 0) + 25,
		"Stock diffuse IBL flipped or lost +Z cube row detail");
	require(sample(4, 0) > sample(4, 2) + 75 && sample(5, 2) > sample(5, 0) + 75,
		"Stock specular IBL flipped, blurred or lost the reflection cube rows");
	bm_release(irradiance);
	bm_release(source);
}

void run(bool debug, ValidationQueue& diagnostics)
{
	SDLGraphicsOperations platform;
	auto windowOwner = createDevelopmentWindow(platform);
	auto* window = windowOwner->toSDLWindow();
	const auto shader = dx::embeddedStockShader(dx::StockShader::ToneMap);
	const auto primitiveShader = dx::embeddedStockShader(dx::StockShader::DefaultMaterial);
	require(shader && primitiveShader, "Engine library did not embed the stock tone map and material shaders");
	// Keep the pass alive until viewport destruction even when submission throws.
	std::unique_ptr<dx::FullscreenPass> tone, copy;
	std::array<std::unique_ptr<dx::FullscreenPass>, 4> bloom;
	std::unique_ptr<dx::EngineVolumetrics> volumetrics;
	std::unique_ptr<dx::EnginePrimitives> primitives;
	std::unique_ptr<dx::EngineForwardModels> models;
	std::unique_ptr<dx::EngineAdaptiveLensMap> adaptive;
	std::unique_ptr<dx::EngineAdaptiveLensMap> entry;
	dx::ViewportRenderer viewport(window, true, debug);
	attachValidationQueue(diagnostics, viewport.device().gpu.Get(), debug);
	tone = std::make_unique<dx::FullscreenPass>(viewport.device().gpu.Get(), dx::CompositionTarget::Format,
		sizeof(ToneMapping), shader.vertex, shader.pixel);
	primitives = std::make_unique<dx::EnginePrimitives>(viewport.device().gpu.Get(),
		primitiveShader.vertex, primitiveShader.pixel, [&viewport](bool) { return activeMenuPrimitiveTarget(viewport); });
	// bmpman dispatches through the actual global engine callback table.
	auto& dispatch = gr_screen;
	primitives->install(dispatch);
	const auto copyShader = dx::embeddedStockShader(dx::StockShader::SceneCopy);
	require(static_cast<bool>(copyShader), "Engine library did not embed the stock scene copy shader");
	copy = std::make_unique<dx::FullscreenPass>(viewport.device().gpu.Get(), dx::CompositionTarget::Format,
		0, copyShader.vertex, copyShader.pixel);
	const auto modelShaders = [](dx::StockShader kind) {
		const auto shader = dx::embeddedStockShader(kind);
		require(static_cast<bool>(shader), "Engine library did not embed a stock forward model shader");
		return dx::EngineForwardModels::ShaderPair{shader.vertex, shader.pixel};
	};
	models = std::make_unique<dx::EngineForwardModels>(viewport.device().gpu.Get(),
		primitives->buffers(), primitives->uniforms(), primitives->bitmaps(),
		modelShaders(dx::StockShader::ForwardDiffuse), modelShaders(dx::StockShader::ForwardDiffuseHdr),
		modelShaders(dx::StockShader::ForwardLit), modelShaders(dx::StockShader::ForwardLitHdr),
		[&viewport] { return activeModelTarget(viewport); });
	models->install(dispatch);
	std::array<Pixel, 4> colorPixels{{{20, 40, 160, 255}, {20, 40, 160, 255},
		{20, 40, 160, 255}, {20, 40, 160, 255}}};
	std::array<std::uint8_t, 4> maskPixels{128, 128, 128, 128};
	Pixel glowPixel{0, 32, 0, 255};
	Pixel argbMaskPixel{255, 255, 255, 128};
	std::array<std::uint16_t, 4> color1555{0xfc00, 0xfc00, 0xfc00, 0xfc00};
	BitmapSession bitmaps;
	verifyStockEnvironment(viewport, primitives->bitmaps(), *copy);
	const auto color = bm_create(32, 2, 2, colorPixels.data(), BMP_TEX_XPARENT);
	const auto mask = bm_create(8, 2, 2, maskPixels.data(), BMP_AABITMAP);
	const auto legacy = bm_create(16, 2, 2, color1555.data(), BMP_TEX_XPARENT);
	const auto glow = bm_create(32, 1, 1, glowPixel.data(), BMP_TEX_XPARENT);
	const auto argbMask = bm_create(32, 1, 1, argbMaskPixel.data(), BMP_TEX_XPARENT);
	require(color >= 0 && mask >= 0 && legacy >= 0 && glow >= 0 && argbMask >= 0,
		"Bitmap manager could not create fixture textures");
	vm_matrix4_set_identity(&gr_model_view_matrix);
	vm_matrix4_set_identity(&gr_projection_matrix);

	dx::SwapChain::Recording frame{};
	require(viewport.beginFrame(frame), "Could not acquire initial SDL frame");
	{
		// Independently verify stock pass-1 and pass-3 resource ownership.
		// The private lens queue exercises their paired resolve separately.
		adaptive = std::make_unique<dx::EngineAdaptiveLensMap>(viewport.device().gpu.Get(), primitives->buffers());
		require(!adaptive->sampled(frame, viewport.transientUpload()), "Lens map became ready before its writer");
		constexpr float corners[][4]{{1,0,0,-1},{0,0,0,-1},{0,1,0,-1},{1,0,0,-1},{0,1,0,-1},{1,1,0,-1}};
		vertex_layout layout;
		layout.add_vertex_component(vertex_format_data::TEX_COORD4, sizeof(corners[0]), 0);
		auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
		dispatch.gf_update_buffer_data(buffer, sizeof(corners), corners);

		AlcubierreBubbleView bubble{};
		bubble.depth_plane = 2;
		bubble.anchor.xyz.z = 8;
		bubble.heading = bubble.view_z = vmd_z_vector;
		bubble.right = bubble.view_x = vmd_x_vector;
		bubble.up = bubble.view_y = vmd_y_vector;
		distortion_material map;
		material_set_distortion(&map, -1, false);
		map.set_warp_bubble(&bubble);
		map.set_lens_pass(1, 16, 8);
		map.set_depth_mode(ZBUFFER_TYPE_NONE);
		map.set_blend_mode(ALPHA_BLEND_NONE);
		gr_projection_matrix = {};
		gr_projection_matrix.a1d[0] = gr_projection_matrix.a1d[5] = 1;
		gr_projection_matrix.a1d[10] = -1.002002f;
		gr_projection_matrix.a1d[11] = -1;
		gr_projection_matrix.a1d[14] = -0.2002002f;
		adaptive->write(frame, viewport.transientUpload(), viewport.transientDescriptors(), true, map,
			PRIM_TYPE_TRIS, layout, 0, 6, buffer);
		const auto sampled = adaptive->sampled(frame, viewport.transientUpload());
		require(sampled && sampled->view.Format == DXGI_FORMAT_R32G32B32A32_FLOAT &&
			sampled->image->GetDesc().Width == 16 && sampled->image->GetDesc().Height == 8,
			"Stock lens map did not publish its ready independent float32 resource");
		entry = std::make_unique<dx::EngineAdaptiveLensMap>(viewport.device().gpu.Get(), primitives->buffers(),
			dx::EngineAdaptiveLensMap::Kind::EntryDepth);
		map.set_lens_pass(3, 16, 8);
		entry->write(frame, viewport.transientUpload(), viewport.transientDescriptors(), true, map,
			PRIM_TYPE_TRIS, layout, 0, 6, buffer);
		const auto entryView = entry->sampled(frame, viewport.transientUpload());
		require(entryView && entryView->image != sampled->image && adaptive->sampled(frame, viewport.transientUpload()),
			"Stock entry map did not retain its distinct native resource");
		dispatch.gf_delete_buffer(buffer);
		vm_matrix4_set_identity(&gr_projection_matrix);
	}
	{
		dx12_fixture::BitmapVfs assets;
		struct RestoreCapability {
			screen& dispatch;
			std::function<bool(gr_capability)> previous;
			~RestoreCapability() { dispatch.gf_is_capable = std::move(previous); }
		} caps{dispatch, dispatch.gf_is_capable};
		dispatch.gf_is_capable = [](gr_capability flag) { return flag == gr_capability::CAPABILITY_BPTC; };
		const auto handle = bm_load("dx12_vfs_cube_bc7", CF_TYPE_HUD);
		require(handle >= 0, "Stock VFS failed to open the authored DX10 BC7 cube");
		dx::EngineBitmaps loader(viewport.device().gpu.Get());
		const auto& cube = loader.resolveCube(handle, frame, viewport.transientUpload());
		const auto desc = cube.resource()->GetDesc();
		require(cube.layerCount() == 6 && desc.MipLevels == 3 && desc.Format == DXGI_FORMAT_BC7_UNORM,
			"Native DX10 BC7 cube view has incorrect faces, mips or stock transfer format");
		cube.createCubeView(viewport.transientDescriptors().allocate().cpu);
		bm_release(handle);
	}
	const auto initialWidth = frame.width;
	const auto initialHeight = frame.height;
	viewport.beginComposition();
	drawStockOverlay(dispatch, {255, 0, 0, 255}, false);
	viewport.endComposition(1.0f);
	present(viewport, {255, 0, 0, 255});

	// Stock HDR bloom only extracts components above 1, before tonemapping.
	{
		constexpr std::array shaderKinds{dx::StockShader::BloomBright, dx::StockShader::BloomHorizontal,
			dx::StockShader::BloomVertical, dx::StockShader::BloomComposite};
		for (std::size_t i = 0; i < bloom.size(); ++i) {
			const auto pair = dx::embeddedStockShader(shaderKinds[i]);
			require(static_cast<bool>(pair), "Stock bloom pair unavailable");
			bloom[i] = std::make_unique<dx::FullscreenPass>(viewport.device().gpu.Get(),
				dx::SceneTargets::colorFormat(dx::SceneTargets::Color::Scene), i == 0 ? 0 : 16, pair.vertex, pair.pixel,
				D3D12_SRV_DIMENSION_TEXTURE2D, i == bloom.size() - 1);
		}
		const auto pixel = [&](float red, bool enabled, bool spatial = false) {
			require(viewport.beginFrame(frame), "Could not open stock bloom fixture frame");
			viewport.beginScene(true);
			const std::array<float, 4> source{red, 0.25f, 0.0f, 1.0f};
			const D3D12_RECT brightPatch{2, 0, 16, 16};
			frame.commands->ClearRenderTargetView(viewport.activeSceneGeometry()->color, source.data(),
				spatial ? 1 : 0, spatial ? &brightPatch : nullptr);
			viewport.endScene();
			if (enabled) {
				viewport.applyBloom(*bloom[0], *bloom[1], *bloom[2], *bloom[3], *copy, 1.0f);
			}
			viewport.beginComposition();
			const ToneMapping settings{0.25f, 0};
			viewport.compositeScene(*tone, &settings);
			viewport.endComposition(1.0f);
			Pixel result{};
			require(viewport.present(false, &result), "Stock HDR bloom did not present");
			return result;
		};
		checkPixel(pixel(0.7f, true), pixel(0.7f, false));
		const auto base = pixel(2.0f, false);
		const auto brighter = pixel(2.0f, true);
		require(brighter[0] > base[0] + 20 && std::abs(int(brighter[1]) - int(base[1])) <= 1,
			"Stock HDR bloom must brighten only the above-threshold red channel");
		// The sampled top-left pixel is outside the bright rectangle. It
		// must remain black with bloom off and receive a red halo with it on.
		const auto darkNeighbor = pixel(4.0f, false, true);
		const auto halo = pixel(4.0f, true, true);
		require(darkNeighbor[0] == 0 && halo[0] > 3 && halo[1] == 0 && halo[2] == 0,
			"Stock bloom did not spread HDR red into an adjacent black pixel");
	}

	// Empty and dense synthetic stock BMPMan voxels isolate the native
	// 3D texture, depth, emissive mips and raymarch from mission assets.
	{
		volumetrics = std::make_unique<dx::EngineVolumetrics>(viewport.device().gpu.Get());
		std::array<std::uint8_t, 2 * 2 * 2 * 4> voxels{};
		graphics::generic_data::volumetric_fog_data data{};
		vm_matrix4_set_identity(&data.p_inv);
		vm_matrix4_set_identity(&data.v_inv);
		data.zNear = 1.0f;
		data.zFar = 100.0f;
		data.nebSize.xyz.x = data.nebSize.xyz.y = data.nebSize.xyz.z = 4.0f;
		data.stepsize = 0.1f;
		data.opacitydistance = 1.0f;
		data.alphalimit = 0.05f;
		data.directionalLightSampleSteps = 1;
		// Sample outside the small test cube so directional absorption
		// doesn't obscure the visible one-channel noise color.
		data.globalLightDirection.xyz.z = 1.0f;
		data.directionalLightStepSize = 100.0f;
		data.noiseColorScale1 = data.noiseColorScale2 = 1.0f;
		data.noiseColorIntensity = 1.3f;
		data.noiseColor[1] = 1.0f;
		data.aspect = 1.0f;
		data.fov = 0.6f;
		std::array<std::uint8_t, 8 * 4> coloredNoise{};
		for (std::size_t offset = 0; offset < coloredNoise.size(); offset += 4) {
			coloredNoise[offset] = 255;
			coloredNoise[offset + 1] = 91;
			coloredNoise[offset + 3] = 255;
		}
		const auto noiseHandle = bm_create_3d(32, 2, 2, 2, coloredNoise.data());
		require(noiseHandle >= 0, "Could not create asymmetric native stock noise fixture");
		for (int test = 0; test < 3; ++test) {
			const bool dense = test > 0;
			for (std::size_t byte = 3; byte < voxels.size(); byte += 4) {
				voxels[byte] = dense ? 255 : 0;
			}
			const auto bitmap = bm_create_3d(32, 2, 2, 2, voxels.data());
			require(bitmap >= 0 && viewport.beginFrame(frame), "Could not acquire stock voxel fixture");
			viewport.beginScene(true);
			constexpr std::array<float, 4> red{1, 0, 0, 1};
			frame.commands->ClearRenderTargetView(viewport.activeSceneGeometry()->color, red.data(), 0, nullptr);
			viewport.beginDeferredGeometry(true);
			viewport.beginDeferredLighting();
			auto& upload = viewport.transientUpload();
			const auto resource = primitives->bitmaps().resolveVolume(bitmap, frame, upload);
			const auto noiseImage = primitives->bitmaps().resolveVolume(test == 2 ? noiseHandle : -1, frame, upload);
			const dx::SceneTargets::SampledColor volume{resource.image, resource.view}, noise{noiseImage.image, noiseImage.view};
			viewport.finishDeferredLighting(nullptr, nullptr, [&](const dx::SceneTargets::VolumetricViews& target) {
				volumetrics->draw(frame, upload, viewport.transientDescriptors(), target, volume,
					dense ? &noise : nullptr, dense, data, *copy);
			});
			viewport.endScene();
			viewport.beginComposition();
			viewport.compositeScene(*copy, nullptr);
			viewport.endComposition(1.0f);
			Pixel pixel{};
			require(viewport.present(false, &pixel), "Stock volumetric density fixture did not present");
			require((dense ? pixel[0] < 24 : pixel[0] == 255) &&
				(test == 2 ? pixel[1] > 10 : pixel[1] == 0) && pixel[2] == 0 && pixel[3] == 255,
				"Stock volumetric shader did not preserve density and asymmetric R/G noise behavior");
			bm_release(bitmap);
		}
		bm_release(noiseHandle);
	}

	// Discard the first bitmap upload, then draw the same handle again. Its
	// resource only becomes resident once the replacement commands submit.
	require(viewport.beginFrame(frame), "Could not acquire bitmap discard frame");
	require(!adaptive->sampled(frame, viewport.transientUpload()),
		"Prior lens map escaped its command-list recording ticket");
	require(!entry->sampled(frame, viewport.transientUpload()),
		"Prior entry map escaped its command-list recording ticket");
	viewport.beginComposition();
	drawStockBitmap(dispatch, color, false);
	viewport.discardFrame();

	require(viewport.beginFrame(frame), "Could not acquire stock bitmap frame");
	viewport.beginComposition();
	drawStockBitmap(dispatch, color, false);
	viewport.endComposition(1.0f);
	present(viewport, {160, 40, 20, 255}); // CPU bytes were BGRA.

	require(viewport.beginFrame(frame), "Could not acquire legacy bitmap frame");
	viewport.beginComposition();
	drawStockBitmap(dispatch, legacy, false);
	viewport.endComposition(1.0f);
	present(viewport, {255, 0, 0, 255}); // CPU bytes were opaque A1R5G5B5 red.

	require(viewport.beginFrame(frame), "Could not acquire alpha mask frame");
	viewport.beginComposition();
	drawStockOverlay(dispatch, {255, 0, 0, 255}, false);
	drawStockBitmap(dispatch, mask, true);
	viewport.endComposition(1.0f);
	present(viewport, {127, 128, 0, 255}); // R8 coverage of a green glyph over red.

	require(viewport.beginFrame(frame), "Could not acquire stock unlit model frame");
	drawStockSceneModel(viewport, dispatch, *copy, color, false);
	present(viewport, {160, 40, 20, 255});
	require(viewport.beginFrame(frame), "Could not acquire stock lit model frame");
	drawStockSceneModel(viewport, dispatch, *copy, color, true);
	present(viewport, {80, 10, 20, 255});

	require(viewport.beginFrame(frame), "Could not acquire glow model frame");
	drawStockSceneModel(viewport, dispatch, *copy, color, true, glow);
	present(viewport, {80, 58, 20, 255});

	require(viewport.beginFrame(frame), "Could not acquire multichannel alpha mask frame");
	viewport.beginComposition();
	drawStockOverlay(dispatch, {255, 0, 0, 255}, false);
	drawStockBitmap(dispatch, argbMask, true);
	viewport.endComposition(1.0f);
	present(viewport, {127, 128, 0, 255});

	// Drop a recording between passes, then verify both render targets remain reusable.
	require(viewport.beginFrame(frame), "Could not acquire discard frame");
	viewport.beginScene(true);
	viewport.endScene();
	viewport.beginComposition();
	drawOverlay(viewport, {255, 0, 255, 255});
	viewport.discardFrame();

	require(viewport.beginFrame(frame), "Could not acquire scene frame after discard");
	drawScene(viewport, *tone, dispatch);
	present(viewport, {154, 181, 0, 255});

	require(SDL_SetWindowSize(window, 480, 300) && SDL_SyncWindow(window),
		"SDL failed to resize the viewport");
	SDL_PumpEvents();
	require(viewport.beginFrame(frame), "Could not acquire resized SDL frame");
	require(frame.width != initialWidth && frame.height != initialHeight,
		"DXGI did not replace its buffers at the new drawable size");
	int width = 0, height = 0;
	require(SDL_GetWindowSizeInPixels(window, &width, &height) &&
		frame.width == static_cast<UINT>(width) && frame.height == static_cast<UINT>(height),
		"DXGI buffers do not match the SDL drawable");
	drawScene(viewport, *tone, dispatch);
	present(viewport, {154, 181, 0, 255});
}

} // namespace

int main(int argc, char** argv)
{
	try {
		const bool debug = argc == 2 && std::string_view(argv[1]) == "--debug";
		if (argc != 1 && !debug) {
			throw std::invalid_argument("Usage: fso_dx12_viewport_probe [--debug]");
		}
		ValidationQueue diagnostics;
		runFrameBridge(debug, diagnostics);
		checkValidationQueue(diagnostics, "Engine bridge");
		diagnostics.Reset();
		runStockDesktopProfile(debug, diagnostics);
		checkValidationQueue(diagnostics, "Stock desktop profile");
		diagnostics.Reset();
		run(debug, diagnostics);
		checkValidationQueue(diagnostics, "SDL viewport");
		if (debug) {
			std::puts("PASS: linked D3D12 debug queues (including teardown)");
		}
		std::puts("PASS: SDL HWND, native WARP viewport, stock primitives, R8 mask, shared lit model, SDR gamma, discard, resize");
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "D3D12 SDL viewport fixture: %s\n", error.what());
		return 1;
	}
}
