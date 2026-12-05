// Physical DXR 1.1 only. Not part of the normal WARP probe or game startup.
#include "graphics/directx12/deferred_ambient_pass.h"
#include "graphics/directx12/deferred_directional_pass.h"
#include "graphics/directx12/forward_model.h"
#include "graphics/directx12/shader_pack.h"
#include "graphics/util/uniform_structs.h"

#define MODEL_SDR_FLAG_MODE_CPP
#include "def_files/data/effects/model_shader_flags.h"
#undef MODEL_SDR_FLAG_MODE_CPP
#undef SDR_FLAG
#include "graphics/directx12/private_compute_pack.h"
#include "graphics/directx12/raytracing_visibility.h"
#include "graphics/directx12/viewport.h"
#include "graphics/shadows.h"

#include <SDL3/SDL.h>
#include <d3d12sdklayers.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string_view>

namespace dx = graphics::directx12;
using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT Width = 4, Height = 1;
constexpr auto VisibilityRead = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
	D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);

void expect(bool condition, const char* message)
{
	if (!condition) {
		throw std::runtime_error(message);
	}
}

vec3d vector(float x, float y, float z)
{
	vec3d result{};
	result.xyz = {x, y, z};
	return result;
}

class SdlVideo {
public:
	SdlVideo()
	{
		if (!SDL_Init(SDL_INIT_VIDEO)) {
			throw std::runtime_error(SDL_GetError());
		}
	}
	~SdlVideo() { SDL_Quit(); }
};

void transition(ID3D12GraphicsCommandList& list, ID3D12Resource& texture,
	D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {&texture, 0, before, after};
	list.ResourceBarrier(1, &barrier);
}

class Readback {
public:
	Readback(dx::ViewportRenderer& viewport, ID3D12Resource& image, D3D12_RESOURCE_STATES state)
	{
		auto* device = viewport.device().gpu.Get();
		const auto desc = image.GetDesc();
		UINT64 bytes = 0;
		device->GetCopyableFootprints(&desc, 0, 1, 0, &_layout, nullptr, nullptr, &bytes);
		expect(bytes != 0 && bytes != UINT64_MAX, "Invalid DXR fixture readback footprint");
		_bytes = static_cast<SIZE_T>(bytes);

		D3D12_RESOURCE_DESC buffer{};
		buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		buffer.Width = bytes;
		buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
		buffer.SampleDesc.Count = 1;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_READBACK;
		heap.VisibleNodeMask = heap.CreationNodeMask = 1;
		dx::check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr, IID_PPV_ARGS(&_resource)), "Create DXR fixture readback");
		viewport.transientUpload().retain(_resource.Get());
		viewport.transientUpload().retain(&image);

		auto& list = *viewport.activeFrame()->commands;
		list.OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		const auto needsTransition = (state & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
		if (needsTransition) {
			transition(list, image, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
		}
		D3D12_TEXTURE_COPY_LOCATION from{};
		from.pResource = &image;
		from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		D3D12_TEXTURE_COPY_LOCATION to{};
		to.pResource = _resource.Get();
		to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		to.PlacedFootprint = _layout;
		list.CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
		if (needsTransition) {
			transition(list, image, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
		}
	}

	template <typename T, std::size_t Words>
	std::array<T, Words> read() const
	{
		std::array<T, Words> words{};
		expect(_layout.Offset <= _bytes && sizeof(words) <= _bytes - _layout.Offset,
			"DXR fixture read exceeds its copy footprint");
		void* mapped = nullptr;
		const D3D12_RANGE range{static_cast<SIZE_T>(_layout.Offset), static_cast<SIZE_T>(_layout.Offset) + sizeof(words)};
		dx::check(_resource->Map(0, &range, &mapped), "Map completed DXR fixture readback");
		std::memcpy(words.data(), static_cast<const std::byte*>(mapped) + _layout.Offset, sizeof(words));
		const D3D12_RANGE noWrites{};
		_resource->Unmap(0, &noWrites);
		return words;
	}

private:
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT _layout{};
	ComPtr<ID3D12Resource> _resource;
	SIZE_T _bytes = 0;
};

dx::RayTracingBuild::BottomLevel buildTriangle(dx::ViewportRenderer& viewport, dx::RayTracingBuild& builder,
	const std::array<float, 9>& vertices)
{
	constexpr std::array<std::uint32_t, 3> indices{0, 1, 2};
	auto& upload = viewport.transientUpload();
	const auto v = upload.allocate(sizeof(vertices), 4);
	const auto i = upload.allocate(sizeof(indices), 4);
	std::memcpy(v.cpu, vertices.data(), sizeof(vertices));
	std::memcpy(i.cpu, indices.data(), sizeof(indices));

	D3D12_RAYTRACING_GEOMETRY_DESC triangle{};
	triangle.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	triangle.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	triangle.Triangles.VertexBuffer = {v.gpu, 3 * sizeof(float)};
	triangle.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	triangle.Triangles.VertexCount = 3;
	triangle.Triangles.IndexBuffer = i.gpu;
	triangle.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	triangle.Triangles.IndexCount = 3;
	return builder.recordBottomLevel({triangle}, *v.resource, *i.resource);
}

dx::RayTracingBuild::TopLevel buildFixture(dx::ViewportRenderer& viewport, dx::RayTracingBuild& builder)
{
	// First opaque triangle centered at X=-2, Z=0; second translated to X=+2.
	dx::RayTracingBuild::Instance ordinary;
	ordinary.geometry = buildTriangle(viewport, builder, {-3, -1, 0, -1, -1, 0, -2, 1, 0});
	ordinary.mask = TLAS_MASK_ALL;
	auto hull = ordinary;
	hull.transform[3] = 4;
	hull.mask = TLAS_MASK_VIEWER_HULL;
	return builder.recordTopLevel({ordinary, hull});
}

dx::SceneTargets::DeferredLightingViews paintGbuffer(dx::SceneTargets& scene, ID3D12GraphicsCommandList& list)
{
	scene.beginGeometry(&list, true);
	scene.beginDeferredGeometry(&list, true);
	const auto gbuffer = scene.deferredGeometryViews(&list);
	constexpr float diffuse[]{0.7f, 0.7f, 0.7f, 1};
	constexpr float specular[]{0.04f, 0.04f, 0.04f, 1};
	constexpr float normal[]{0, 0, 1, 0.5f};
	list.ClearRenderTargetView(gbuffer.colors[static_cast<UINT>(dx::SceneTargets::Color::Scene)], diffuse, 0, nullptr);
	list.ClearRenderTargetView(gbuffer.colors[static_cast<UINT>(dx::SceneTargets::Color::Specular)], specular, 0, nullptr);
	for (LONG lane = 0; lane < 3; ++lane) {
		const D3D12_RECT pixel{lane, 0, lane + 1, 1};
		constexpr float x[]{-2, 2, 0};
		const float position[]{x[lane], 0, 0.01f, 1};
		list.ClearRenderTargetView(gbuffer.colors[static_cast<UINT>(dx::SceneTargets::Color::Position)], position, 1, &pixel);
		list.ClearRenderTargetView(gbuffer.colors[static_cast<UINT>(dx::SceneTargets::Color::Normal)], normal, 1, &pixel);
	}
	// Lane 3 remains the cleared stock background (zero position/normal).
	return scene.beginDeferredLighting(&list);
}

float decodeHalf(std::uint16_t bits)
{
	const int exponent = (bits >> 10) & 31;
	const int fraction = bits & 1023;
	expect(!(bits & 0x8000) && exponent != 31, "DXR fixture expected finite nonnegative lighting");
	return exponent ? std::ldexp(1.0f + fraction / 1024.0f, exponent - 15) :
		std::ldexp(static_cast<float>(fraction), -24);
}

void checkDebug(const ComPtr<ID3D12InfoQueue>& queue)
{
	if (!queue) {
		return;
	}
	expect(queue->GetNumMessagesDiscardedByMessageCountLimit() == 0, "DXR debug queue overflowed");
	for (UINT64 i = 0; i < queue->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
		SIZE_T bytes = 0;
		dx::check(queue->GetMessage(i, nullptr, &bytes), "Size DXR debug message");
		auto data = std::make_unique<std::byte[]>(bytes);
		auto* entry = reinterpret_cast<D3D12_MESSAGE*>(data.get());
		dx::check(queue->GetMessage(i, entry, &bytes), "Read DXR debug message");
		if (entry->Severity == D3D12_MESSAGE_SEVERITY_ERROR || entry->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
			std::fprintf(stderr, "D3D12 debug: %s\n", entry->pDescription);
			throw std::runtime_error("D3D12 debug layer reported errors in the DXR fixture");
		}
	}
}

void runForwardWitness(dx::ViewportRenderer& viewport, dx::RayTracingBuild& builder)
{
	struct Vertex {
		float position[4], uv[4], normal[3], tangent[4];
	};
	const auto vertex = [](float x, float y) -> Vertex {
		return {{x, y, -0.5f, 1.0f}, {0.5f, 0.5f, 0, 1}, {0, 0, 1}, {1, 0, 0, 1}};
	};
	const D3D12_INPUT_ELEMENT_DESC elements[] = {
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, uv), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, normal), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 4, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, tangent), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	};
	auto* device = viewport.device().gpu.Get();
	const auto ordinaryShaders = dx::embeddedStockShader(dx::StockShader::ForwardDynamic);
	const auto rayShaders = dx::embeddedStockShader(dx::StockShader::ForwardDynamicRay);
	expect(ordinaryShaders && rayShaders, "Forward DXR witness needs the audited embedded ordinary and inline-ray shaders");

	dx::ForwardModel::Format format{dx::SceneTargets::colorFormat(dx::SceneTargets::Color::Scene), dx::SceneTargets::DepthFormat};
	format.dynamicMaterial = true;
	const dx::ForwardModel ordinary(device, format, {elements, static_cast<UINT>(std::size(elements))},
		ordinaryShaders.vertex, ordinaryShaders.pixel);
	format.rayShadows = true;
	const dx::ForwardModel inlineRay(device, format, {elements, static_cast<UINT>(std::size(elements))},
		rayShaders.vertex, rayShaders.pixel);
	dx::SceneTargets scene(device, Width, Height);

	dx::SwapChain::Recording frame{};
	expect(viewport.beginFrame(frame), "Cannot acquire the hardware forward DXR witness recording");
	try {
		auto& list = *frame.commands;
		auto& upload = viewport.transientUpload();
		auto& descriptors = viewport.transientDescriptors();

		// Pixel centers in view X are [-.75, -.25, .25, .75]. Only the
		// first world ray toward +Z intersects the synthetic opaque caster.
		dx::RayTracingBuild::Instance blocker;
		blocker.geometry = buildTriangle(viewport, builder, {-1.0f, -1.0f, 0, -0.5f, -1.0f, 0, -0.75f, 1.0f, 0});
		blocker.mask = TLAS_MASK_ALL;
		auto nearest = builder.recordTopLevel({blocker});
		auto shifted = blocker;
		shifted.transform[3] = 3;
		auto miss = builder.recordTopLevel({shifted});

		const std::array vertices{vertex(-1, -1), vertex(3, -1), vertex(-1, 3)};
		const auto vb = upload.allocate(sizeof(vertices), alignof(Vertex));
		std::memcpy(vb.cpu, vertices.data(), sizeof(vertices));
		const D3D12_VERTEX_BUFFER_VIEW vertexView{vb.gpu, sizeof(vertices), sizeof(Vertex)};
		graphics::model_uniform_data uniforms{};
		for (auto* matrix : {&uniforms.modelViewMatrix, &uniforms.modelMatrix, &uniforms.viewMatrix,
			&uniforms.projMatrix, &uniforms.textureMatrix, &uniforms.prevModelMatrix}) {
			for (std::size_t i = 0; i < 4; ++i) {
				matrix->a2d[i][i] = 1;
			}
		}
		// Keep the stock view position negative Z while producing a legal
		// clip depth of +0.5 for the preserved hardware DSV/LESS test.
		uniforms.projMatrix.a2d[2][2] = -1;
		uniforms.color.xyzw = {0.8f, 0.8f, 0.8f, 1};
		uniforms.effect_num = -1;
		uniforms.n_lights = 1;
		uniforms.defaultGloss = 0.4f;
		uniforms.ambientFactor = vector(0.05f, 0.05f, 0.05f);
		uniforms.diffuseFactor = vector(1, 1, 1);
		uniforms.lights[0].position.xyzw = {0, 0, 1, 0};
		uniforms.lights[0].diffuse_color = vector(1, 1, 1);
		uniforms.lights[0].light_type = static_cast<int>(Light_Type::Directional);

		dx::DeferredDirectionalShadow::CascadeConstants rayData{};
		rayData.common.rtShadowSampleCount = 1;
		rayData.common.shadow_ray_cull_mask = SHADOW_RAY_CULL_MASK_EXCLUDE_VIEWER_HULL;
		const auto rayConstants = upload.uploadConstants(&rayData, sizeof(rayData));

		D3D12_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
		sampler.MaxAnisotropy = 1;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		const auto draw = [&](const dx::ForwardModel& model, const dx::ForwardModel::RayShadow* rays, bool checkFalseRoute) {
			scene.beginGeometry(&list, true);
			const auto view = scene.sceneGeometryViews(&list);
			const dx::ForwardModel::Target target{view.color, view.depth,
				{0, 0, static_cast<float>(Width), static_cast<float>(Height), 0, 1},
				{0, 0, static_cast<LONG>(Width), static_cast<LONG>(Height)}};
			uniforms.flags = MODEL_SDR_FLAG_LIGHT | (rays ? MODEL_SDR_FLAG_SHADOWS : 0);
			const auto block = upload.uploadConstants(&uniforms, dx::ForwardModel::ModelDataBytes);
			const auto bind = [&](const dx::ForwardModel::RayShadow* use) {
				model.bindMaps(&list, descriptors, upload, target, block, {}, sampler, 0, nullptr, nullptr, nullptr, nullptr, use);
			};
			if (checkFalseRoute) {
				auto invalid = *rays;
				invalid.query.commands = nullptr;
				for (const auto* rejected : std::array<const dx::ForwardModel::RayShadow*, 2>{nullptr, &invalid}) {
					bool refused = false;
					try {
						bind(rejected);
					} catch (const std::invalid_argument&) {
						refused = true;
					}
					expect(refused, "Forward ray model accepted a missing or foreign command-list lease");
				}
			}
			bind(rays);
			list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			list.IASetVertexBuffers(0, 1, &vertexView);
			list.DrawInstanced(3, 1, 0, 0);
			scene.endGeometry(&list);
			const auto image = scene.sampledColor(dx::SceneTargets::Color::Scene);
			constexpr auto sample = static_cast<D3D12_RESOURCE_STATES>(
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			return Readback(viewport, *image.image, sample);
		};

		const auto baseline = draw(ordinary, nullptr, false);
		const dx::ForwardModel::RayShadow hit{rayConstants, builder.retainForQuery(nearest)};
		const auto blocked = draw(inlineRay, &hit, true);
		const dx::ForwardModel::RayShadow clear{rayConstants, builder.retainForQuery(miss)};
		const auto unobstructed = draw(inlineRay, &clear, false);
		nearest = {};
		miss = {};
		blocker.geometry = {};
		shifted.geometry = {};
		const auto fence = viewport.synchronizationPoint();
		expect(viewport.present(true), "Forward DXR witness present failed");
		expect(fence.wait(10'000'000'000ULL), "Forward DXR witness did not reach its GPU fence");

		const auto reference = baseline.read<std::uint16_t, 4 * Width>();
		const auto shaded = blocked.read<std::uint16_t, 4 * Width>();
		const auto visible = unobstructed.read<std::uint16_t, 4 * Width>();
		for (UINT x = 0; x < Width; ++x) {
			const auto r = decodeHalf(reference[4 * x]);
			const auto s = decodeHalf(shaded[4 * x]);
			const auto u = decodeHalf(visible[4 * x]);
			expect(decodeHalf(shaded[4 * x + 3]) == 1 && decodeHalf(visible[4 * x + 3]) == 1 &&
				r > 0.075f && std::abs(u - r) < 0.005f,
				"Forward DXR witness failed opaque draw or ordinary versus inline no-hit control");
			if (x == 0) {
				expect(s > 0.025f && s < r - 0.025f,
					"Forward inline ray did not suppress direct sunlight while preserving ambient on the blocked pixel");
			} else {
				expect(std::abs(s - r) < 0.005f, "Forward inline ray shadow spilled into an unblocked pixel");
			}
		}
	} catch (...) {
		if (viewport.activeFrame()) {
			try { viewport.discardFrame(); } catch (...) {}
		}
		try { viewport.drain(); } catch (...) {}
		throw;
	}
}


void run(SDL_Window* window, const std::vector<char>& shader, bool debug, bool pointTest, bool aoTest, bool forwardTest)
{
	dx::ViewportRenderer viewport(window, false, debug);
	ComPtr<ID3D12InfoQueue> infoQueue;
	if (debug) {
		dx::check(viewport.device().gpu->QueryInterface(IID_PPV_ARGS(&infoQueue)), "Acquire native DXR debug queue");
	}
	dx::RayTracingBuild builder(viewport);
	dx::RayTracingDirectionalVisibility pass(viewport, shader.data(), shader.size());
	dx::DeferredDirectionalPass directional(viewport.device().gpu.Get());
	dx::SceneTargets scene(viewport.device().gpu.Get(), Width, Height);
	dx::SwapChain::Recording frame{};

	// A discarded BLAS/TLAS may not be reused, even on its old swap slot.
	expect(viewport.beginFrame(frame), "Cannot acquire discard test recording");
	const auto discarded = buildFixture(viewport, builder);
	viewport.discardFrame();
	expect(viewport.beginFrame(frame), "Cannot reacquire native ray fixture recording");
	bool staleRejected = false;
	try {
		(void)builder.retainForQuery(discarded);
	} catch (const std::invalid_argument&) {
		staleRejected = true;
	}
	expect(staleRejected, "Discarded native ray structure was accepted");

	auto& list = *frame.commands;
	auto top = buildFixture(viewport, builder);
	const auto target = paintGbuffer(scene, list);
	dx::RayTracingDirectionalVisibility::Parameters params{};
	for (int i = 0; i < 4; ++i) {
		params.inverseView.a2d[i][i] = 1;
	}
	const auto origin = vector(100000, 200000, -300000);
	params.worldViewAnchor = origin;
	params.viewDirectionToLight = vector(0, 0, 1);
	params.nearPlane = 0.01f;
	params.farPlane = 1000000;
	params.sampleCount = 1;
	auto ordinaryImage = pass.record(builder, top, origin, target, params);
	params.allowViewerHull = true;
	auto cockpitImage = pass.record(builder, top, origin, target, params);
	const auto ordinary = pass.retainForRead(ordinaryImage);
	const auto cockpit = pass.retainForRead(cockpitImage);
	const Readback worldMask(viewport, *ordinary.image, VisibilityRead);
	const Readback cockpitMask(viewport, *cockpit.image, VisibilityRead);
	std::unique_ptr<dx::RayTracingDirectionalVisibility> pointPass;
	std::optional<Readback> pointWorldMask, pointCockpitMask, pointBeyondEmitterMask;
	std::optional<Readback> coneForward, coneBack, coneDual;
	std::optional<Readback> tubeOccluded, tubeBeyondEmitter;
	if (pointTest) {
		const auto bytecode = dx::embeddedPrivateCompute(dx::PrivateComputeShader::PointRayVisibility);
		expect(bytecode.pShaderBytecode && bytecode.BytecodeLength,
			"The point test requires FSO_D3D12_EMBED_PRIVATE_COMPUTE");
		pointPass = std::make_unique<dx::RayTracingDirectionalVisibility>(viewport, bytecode.pShaderBytecode,
			bytecode.BytecodeLength, dx::RayTracingDirectionalVisibility::ShaderKind::Point);
		dx::PointRayVisibilityParameters point{};
		point.inverseReceiverView = params.inverseView;
		point.worldViewAnchor = origin;
		point.nearPlane = params.nearPlane;
		point.packedFarDistance = params.farPlane;
		point.influenceRadius = 10.0f;
		point.sampleCount = 1;
		point.modelView.a2d[3][2] = 5.0f;
		const auto mask = [&] {
			const auto image = pointPass->recordPoint(builder, top, origin, target, point);
			return pointPass->retainForRead(image);
		};
		pointWorldMask.emplace(viewport, *mask().image, VisibilityRead);
		point.allowViewerHull = true;
		pointCockpitMask.emplace(viewport, *mask().image, VisibilityRead);
		// Both triangles are strictly behind this finite point emitter.
		point.modelView.a2d[3][2] = -0.25f;
		pointBeyondEmitterMask.emplace(viewport, *mask().image, VisibilityRead);

		point.modelView.a2d[3][2] = 5.0f;
		point.cone = dx::ConeRayVisibilityShape{vector(0, 0, -1), 0.9f, false};
		coneForward.emplace(viewport, *mask().image, VisibilityRead);
		point.cone->direction = vector(0, 0, 1);
		coneBack.emplace(viewport, *mask().image, VisibilityRead);
		point.cone->dual = true;
		coneDual.emplace(viewport, *mask().image, VisibilityRead);

		// Choose a very short interior tube along X at Z=5 so either
		// clamped endpoint still puts the test rays inside both casters.
		point.cone.reset();
		point.tube = dx::TubeRayVisibilityShape{18.2f};
		point.influenceRadius = 9.0f;
		point.modelView.a2d[2][0] = -1.0f;
		point.modelView.a2d[3][0] = 9.1f;
		tubeOccluded.emplace(viewport, *mask().image, VisibilityRead);
		point.modelView.a2d[3][2] = -0.25f;
		tubeBeyondEmitter.emplace(viewport, *mask().image, VisibilityRead);
	}
	auto& descriptors = viewport.transientDescriptors();
	auto& upload = viewport.transientUpload();
	const auto primary = vector(1, 1, 1);
	const auto secondary = vector(0.25f, 0.25f, 0.25f);
	const auto clearLight = [&] {
		constexpr float zero[4]{};
		list.ClearRenderTargetView(target.output, zero, 0, nullptr);
	};
	std::unique_ptr<dx::RayTracingDirectionalVisibility> aoPass;
	std::unique_ptr<dx::DeferredAmbientPass> ambient;
	std::optional<Readback> nearAo, farAo, beyondAo, combinedAo, ambientBase, ambientShaded;
	if (aoTest) {
		const auto bytecode = dx::embeddedPrivateCompute(dx::PrivateComputeShader::AmbientRayOcclusion);
		expect(bytecode.pShaderBytecode && bytecode.BytecodeLength, "The AO test requires FSO_D3D12_EMBED_PRIVATE_COMPUTE");
		aoPass = std::make_unique<dx::RayTracingDirectionalVisibility>(viewport, bytecode.pShaderBytecode,
			bytecode.BytecodeLength, dx::RayTracingDirectionalVisibility::ShaderKind::AmbientOcclusion);
		ambient = std::make_unique<dx::DeferredAmbientPass>(viewport.device().gpu.Get());
		dx::RayTracingBuild::Instance nearby;
		nearby.geometry = buildTriangle(viewport, builder, {-24, -24, 0, 24, -24, 0, 0, 24, 0});
		nearby.mask = TLAS_MASK_ALL;
		nearby.transform[11] = -0.5f;
		auto distant = nearby;
		distant.transform[11] = 0.75f;
		auto outside = nearby;
		outside.transform[11] = 8.0f;
		dx::RayTracingDirectionalVisibility::AmbientOcclusionParameters ao{};
		ao.inverseView = params.inverseView;
		ao.worldViewAnchor = origin;
		ao.nearPlane = params.nearPlane;
		ao.farPlane = params.farPlane;
		ao.radius = 6;
		ao.strength = 1;
		ao.sampleCount = 1;
		const auto sample = [&](const std::vector<dx::RayTracingBuild::Instance>& instances) {
			const auto tlas = builder.recordTopLevel(instances);
			const auto map = aoPass->recordAmbientOcclusion(builder, tlas, origin, target, ao);
			return aoPass->retainForRead(map);
		};
		const auto nearest = sample({nearby});
		nearAo.emplace(viewport, *nearest.image, VisibilityRead);
		farAo.emplace(viewport, *sample({distant}).image, VisibilityRead);
		beyondAo.emplace(viewport, *sample({outside}).image, VisibilityRead);
		combinedAo.emplace(viewport, *sample({distant, nearby}).image, VisibilityRead);
		clearLight();
		ambient->draw(&list, descriptors, upload, target, primary, params.nearPlane);
		ambientBase.emplace(viewport, *target.composite, D3D12_RESOURCE_STATE_RENDER_TARGET);
		clearLight();
		ambient->draw(&list, descriptors, upload, target, primary, params.nearPlane, nullptr, &nearest);
		ambientShaded.emplace(viewport, *target.composite, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}
	const auto drawUnshadowed = [&](const vec3d& sun) {
		directional.draw(&list, descriptors, upload, target, sun, params.viewDirectionToLight, params.nearPlane);
	};
	clearLight();
	drawUnshadowed(secondary);
	const Readback secondOnly(viewport, *target.composite, D3D12_RESOURCE_STATE_RENDER_TARGET);
	clearLight();
	drawUnshadowed(primary);
	drawUnshadowed(secondary);
	const Readback baseline(viewport, *target.composite, D3D12_RESOURCE_STATE_RENDER_TARGET);
	clearLight();
	directional.drawRayTraced(&list, descriptors, upload, target, primary, params.viewDirectionToLight, params.nearPlane, ordinary);
	drawUnshadowed(secondary);
	const Readback shaded(viewport, *target.composite, D3D12_RESOURCE_STATE_RENDER_TARGET);

	scene.finishDeferredLighting(&list);
	scene.endGeometry(&list);
	// Drop every live caller handle before ExecuteCommandLists. Descriptor,
	// scratch, TLAS/BLAS and visibility textures must survive via frame leases.
	top = {};
	ordinaryImage = {};
	cockpitImage = {};
	const auto fence = viewport.synchronizationPoint();
	expect(viewport.present(true), "DXR fixture present failed");
	expect(fence.wait(10'000'000'000ULL), "DXR fixture did not reach its GPU fence");

	expect(worldMask.read<float, Width>() == std::array<float, Width>{0, 1, 1, 1},
		"DXR world visibility should hit only the ordinary triangle");
	expect(cockpitMask.read<float, Width>() == std::array<float, Width>{0, 0, 1, 1},
		"DXR cockpit visibility should also hit the translated viewer triangle");
	if (pointTest) {
		expect(pointWorldMask->read<float, Width>() == std::array<float, Width>{0, 1, 1, 1},
			"Point visibility should hit the ordinary caster but exclude the player hull");
		expect(pointCockpitMask->read<float, Width>() == std::array<float, Width>{0, 0, 1, 1},
			"Point cockpit visibility should include the translated player hull");
		expect(pointBeyondEmitterMask->read<float, Width>() == std::array<float, Width>{1, 1, 1, 1},
			"Point visibility counted a blocker behind the emitter");
		expect(coneForward->read<float, Width>() == std::array<float, Width>{0, 0, 1, 1},
			"Cone visibility missed the casters inside the front lobe");
		expect(coneBack->read<float, Width>() == std::array<float, Width>{1, 1, 1, 1},
			"Single-cone visibility traced surfaces behind the cone");
		expect(coneDual->read<float, Width>() == std::array<float, Width>{0, 0, 1, 1},
			"Dual-cone visibility missed the rear lobe");
		expect(tubeOccluded->read<float, Width>() == std::array<float, Width>{0, 0, 1, 1},
			"Tube visibility missed a caster before a selected finite emitter");
		expect(tubeBeyondEmitter->read<float, Width>() == std::array<float, Width>{1, 1, 1, 1},
			"Tube visibility counted a caster behind the selected finite emitter");
	}
	if (aoTest) {
		constexpr UINT receiver = 2;
		const auto nearest = nearAo->read<float, Width>()[receiver];
		const auto distant = farAo->read<float, Width>()[receiver];
		const auto beyond = beyondAo->read<float, Width>()[receiver];
		const auto mixed = combinedAo->read<float, Width>()[receiver];
		expect(0 < nearest && nearest < distant && distant < 1 && beyond == 1 &&
			std::abs(mixed - nearest) < 0.002f, "DXR ambient occlusion lost closest-hit distance or finite radius");
		const auto base = decodeHalf(ambientBase->read<std::uint16_t, Width * 4>()[receiver * 4]);
		const auto shadedAmbient = decodeHalf(ambientShaded->read<std::uint16_t, Width * 4>()[receiver * 4]);
		expect(base > 0.0f && std::abs(shadedAmbient - base * nearest) < 0.003f,
			"DXR ambient visibility did not multiply the ordinary ambient receiver");
	}
	const auto baselinePixels = baseline.read<std::uint16_t, Width * 4>();
	const auto shadedPixels = shaded.read<std::uint16_t, Width * 4>();
	const auto secondaryPixels = secondOnly.read<std::uint16_t, Width * 4>();
	for (UINT lane = 0; lane < 3; ++lane) {
		const auto base = decodeHalf(baselinePixels[lane * 4]);
		const auto got = decodeHalf(shadedPixels[lane * 4]);
		const auto second = decodeHalf(secondaryPixels[lane * 4]);
		expect(base > second && second > 0.0f, "DXR light readback did not exercise nonzero primary and secondary light");
		expect(std::abs(got - (lane == 0 ? second : base)) <= 0.003f,
			"DXR visibility did not attenuate only the first sun on the blocked receiver");
	}
	expect(shadedPixels[12] == 0 && baselinePixels[12] == 0, "DXR composition unexpectedly shaded cleared background");
	for (UINT i = 0; i < dx::SwapChain::BufferCount; ++i) {
		expect(viewport.beginFrame(frame), "Cannot acquire DXR frame to recycle retirements");
		expect(viewport.present(true), "DXR fixture frame retirement present failed");
	}
	viewport.drain();
	if (forwardTest) {
		runForwardWitness(viewport, builder);
	}
	checkDebug(infoQueue);
}

} // namespace

int main(int argc, char** argv)
{
	try {
		bool debug = false, pointTest = false, aoTest = false, forwardTest = false;
		const auto usage = [] {
			throw std::invalid_argument("Usage: fso_dx12_ray_visibility_probe <raytracing_visibility.cs_6_5.dxil> [--debug] [--point] [--ao] [--forward]");
		};
		if (argc < 2 || argc > 6) {
			usage();
		}
		for (int i = 2; i < argc; ++i) {
			const std::string_view option{argv[i]};
			if (option == "--debug" && !debug) {
				debug = true;
			} else if (option == "--point" && !pointTest) {
				pointTest = true;
			} else if (option == "--ao" && !aoTest) {
				aoTest = true;
			} else if (option == "--forward" && !forwardTest) {
				forwardTest = true;
			} else {
				usage();
			}
		}
		std::ifstream input(std::filesystem::u8path(argv[1]), std::ios::binary);
		std::vector<char> shader((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		expect(shader.size() > 4 && std::memcmp(shader.data(), "DXBC", 4) == 0,
			"Expected a compiled DXIL visibility shader");
		SdlVideo video;
		std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
			SDL_CreateWindow("FSO DX12 ray visibility probe", 320, 200, 0), SDL_DestroyWindow);
		if (!window || !SDL_SyncWindow(window.get())) {
			throw std::runtime_error(SDL_GetError());
		}
		SDL_PumpEvents();
		run(window.get(), shader, debug, pointTest, aoTest, forwardTest);
		std::puts("PASS: hardware DXR masks, translated casters, frame retention, first-sun attenuation");
		if (pointTest) {
			std::puts("PASS: DXR finite point/tube ranges and single/dual cone visibility (synthetic G-buffer)");
		}
		if (aoTest) {
			std::puts("PASS: DXR finite-radius closest hits and ambient attenuation (synthetic G-buffer)");
		}
		if (forwardTest) {
			std::puts("PASS: hardware forward model inline rays, blocked/clear controls, and fail-closed lease binding");
		}
		return 0;
	} catch (const std::exception& e) {
		std::fprintf(stderr, "DXR visibility probe failed: %s\n", e.what());
		return 1;
	}
}
