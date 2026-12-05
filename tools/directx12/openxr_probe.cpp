#include "bmpman/bmpman.h"
#include "graphics/directx12/engine_buffer_hooks.h"
#include "graphics/directx12/native_openxr_model_capture.h"
#include "graphics/directx12/native_openxr_stock_draw.h"
#include "graphics/directx12/solid_draw.h"
#include "graphics/grinternal.h"
#include "graphics/matrix.h"
#include "graphics/shadows.h"
#include "math/vecmat.h"
#include "model/modelrender.h"

#include <d3d12sdklayers.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dx = graphics::directx12;
using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto StereoImages = 2;

void require(bool predicate, const char* message)
{
	if (!predicate) {
		throw std::runtime_error(message);
	}
}

[[noreturn]] void failUnretired(const char* message, UINT code) noexcept
{
	std::fprintf(stderr, "FAIL: %s\n", message);
	std::fflush(stderr);
	TerminateProcess(GetCurrentProcess(), code);
	std::abort();
}

void requireXr(XrResult result, const char* operation)
{
	if (result != XR_SUCCESS) {
		throw std::runtime_error(std::string(operation) + ": XrResult " + std::to_string(static_cast<int>(result)));
	}
}

// Native xrWaitFrame and runtime destruction cannot be interrupted by the
// application. A stuck runtime must not hang this standalone test forever.
// Only the current probe process is killed, and only on this failure path.
class ProbeWatchdog {
public:
	ProbeWatchdog() : _thread([this] {
		std::unique_lock<std::mutex> lock(_mutex);
		if (!_condition.wait_for(lock, 55s, [this] { return _done; })) {
			failUnretired("Private native DX12 OpenXR probe hung in runtime/GPU work or teardown", 124);
		}
	}) {}
	~ProbeWatchdog()
	{
		{
			std::lock_guard<std::mutex> lock(_mutex);
			_done = true;
		}
		_condition.notify_one();
		_thread.join();
	}
private:
	std::mutex _mutex;
	std::condition_variable _condition;
	bool _done = false;
	std::thread _thread;
};

struct XrInstanceOwner {
	XrInstance handle = XR_NULL_HANDLE;
	~XrInstanceOwner() { close(); }
	XrResult close() noexcept
	{
		const auto owned = handle;
		handle = XR_NULL_HANDLE;
		return owned == XR_NULL_HANDLE ? XR_SUCCESS : xrDestroyInstance(owned);
	}
};

struct WinEvent {
	HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	~WinEvent() { if (handle) { CloseHandle(handle); } }
};

void createInstance(XrInstanceOwner& instance)
{
	uint32_t count = 0;
	requireXr(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr), "Discover OpenXR extension count");
	require(count > 0 && count < 1024, "Unexpected OpenXR extension count or no installed runtime");
	std::vector<XrExtensionProperties> extensions(count);
	for (auto& extension : extensions) {
		extension.type = XR_TYPE_EXTENSION_PROPERTIES;
	}
	requireXr(xrEnumerateInstanceExtensionProperties(nullptr, count, &count, extensions.data()),
		"Discover OpenXR extensions");
	require(count <= extensions.size() && std::any_of(extensions.begin(), extensions.begin() + count,
		[](const XrExtensionProperties& entry) {
			return std::strcmp(entry.extensionName, dx::NativeOpenXRRequirements::ExtensionName) == 0;
		}), "The current runtime does not support XR_KHR_D3D12_enable");
	XrInstanceCreateInfo info{};
	info.type = XR_TYPE_INSTANCE_CREATE_INFO;
	std::snprintf(info.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "FSO private D3D12 OpenXR probe");
	info.applicationInfo.applicationVersion = 1;
	info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
	const char* enabled[] = {dx::NativeOpenXRRequirements::ExtensionName};
	info.enabledExtensionCount = 1;
	info.enabledExtensionNames = enabled;
	requireXr(xrCreateInstance(&info, &instance.handle), "Create OpenXR probe instance");
}

dx::Device createRuntimeDevice(const dx::NativeOpenXRRequirements& requirements, bool debug)
{
	if (debug) {
		ComPtr<ID3D12Debug> layer;
		dx::check(D3D12GetDebugInterface(IID_PPV_ARGS(layer.GetAddressOf())), "Get D3D12 debug layer (Windows Graphics Tools)");
		layer->EnableDebugLayer();
	}
	dx::Device device;
	dx::check(CreateDXGIFactory2(debug ? DXGI_CREATE_FACTORY_DEBUG : 0, IID_PPV_ARGS(device.factory.GetAddressOf())),
		"Create OpenXR probe DXGI factory");
	auto adapter = requirements.findAdapter(*device.factory.Get());
	DXGI_ADAPTER_DESC1 desc{};
	dx::check(adapter->GetDesc1(&desc), "Read the runtime-selected OpenXR adapter");
	require(!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE), "OpenXR validation requires the runtime's physical adapter");
	dx::check(D3D12CreateDevice(adapter.Get(), requirements.minimumFeatureLevel(), IID_PPV_ARGS(device.gpu.GetAddressOf())),
		"Create D3D12 device at the runtime's required feature level");
	D3D12_COMMAND_QUEUE_DESC queue{};
	queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	dx::check(device.gpu->CreateCommandQueue(&queue, IID_PPV_ARGS(device.graphicsQueue.GetAddressOf())),
		"Create direct queue on the runtime-selected adapter");
	return device;
}

// A fixed two-layer texture is uploaded once, before any headset frame.
// Layer 0 is the world checker; layer 1 is the same retained HUD in both eyes.
void preload(ID3D12Device& device, ID3D12CommandQueue& queue, dx::TextureUpload& texture)
{
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> commands;
	ComPtr<ID3D12Fence> completion;
	WinEvent event;
	require(event.handle != nullptr, "Create preload fence event");
	dx::check(device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create XR preload allocator");
	dx::check(device.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create XR preload command list");
	dx::check(device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(completion.GetAddressOf())), "Create XR preload fence");
	dx::check(completion->SetEventOnCompletion(1, event.handle), "Arm XR preload fence");
	const std::array<uint32_t, 4> world{0xff1821ff, 0xff3ced24, 0xffe75c16, 0xfff1ed2e};
	const std::array<uint32_t, 4> panel{0xffffeeff, 0xff221c16, 0xff221c16, 0xffffeeff};
	const dx::TextureUpload::Source sources[] = {{world.data(), 8, sizeof(world)}, {panel.data(), 8, sizeof(panel)}};
	dx::FrameUpload upload(&device);
	upload.begin(0);
	texture.recordUpload(commands.Get(), upload, sources, 2);
	dx::check(commands->Close(), "Close XR preload command list");
	ID3D12CommandList* lists[] = {commands.Get()};
	queue.ExecuteCommandLists(1, lists);
	upload.finish(true);
	if (FAILED(queue.Signal(completion.Get(), 1)) && FAILED(queue.Signal(completion.Get(), 1))) {
		if (SUCCEEDED(device.GetDeviceRemovedReason())) {
			// Do not free storage referenced by unretired GPU commands.
			failUnretired("Native DX12 OpenXR upload fence failed with work still in flight", 125);
		}
		throw std::runtime_error("Signal XR preload fence: device removed");
	}
	if (WaitForSingleObject(event.handle, 7000) != WAIT_OBJECT_0 || completion->GetCompletedValue() != 1) {
		if (SUCCEEDED(device.GetDeviceRemovedReason()) && completion->GetCompletedValue() != 1) {
			failUnretired("Native DX12 OpenXR upload fence failed with work still in flight", 125);
		}
		throw std::runtime_error("XR preload GPU fence failed");
	}
}

class PreparedProbeDraw final : public dx::PreparedOpenXRGameDraw {
public:
	explicit PreparedProbeDraw(const dx::NativeOpenXRBinding& binding)
		: _samples(&binding.device(), dx::CompositionTarget::Format),
		  _assets(&binding.device(), 2, 2, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM), _queue(&binding.graphicsQueue())
	{
		preload(binding.device(), binding.graphicsQueue(), _assets);
	}

	struct Observations {
		std::array<float, StereoImages> projectedCenters{};
		std::array<bool, StereoImages> world{}, hud{};
	};
	const Observations& observations() const noexcept { return _seen; }
	void resetObservations() noexcept { _seen = {}; }

	std::unique_ptr<EyeBinding> bindExternalEye(const dx::OpenXREyeSceneDraw::Context& context,
		dx::CompositionTarget* composition) const override
	{
		if (_active || context.pass.queue != _queue || context.pass.eyeIndex >= StereoImages ||
			context.pass.commands.GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
			return nullptr;
		}
		auto scope = std::make_unique<Binding>(*this);
		_active = &context;
		_composition = composition;
		return scope;
	}

	bool drawPreparedWorld(const dx::OpenXREyeSceneDraw::Context& context) const override
	{
		if (_active != &context || _composition) {
			return false;
		}
		const auto& pass = context.pass;
		const auto views = context.scene.sceneGeometryViews(&pass.commands);
		std::array<dx::BitmapDraw::Vertex, 4> vertices;
		static constexpr std::array<std::array<float, 2>, 4> Corners{{{-0.33f, 0.33f}, {0.33f, 0.33f},
			{-0.33f, -0.33f}, {0.33f, -0.33f}}};
		static constexpr std::array<std::array<float, 2>, 4> Uv{{{0, 0}, {1, 0}, {0, 1}, {1, 1}}};
		for (std::size_t i = 0; i < vertices.size(); ++i) {
			// The card is fixed at a known location, two metres forward in
			// engine-handed LOCAL space. Stock native projection and pose
			// place it independently in each eye. Point the headset forward.
			const vec3d point{{{Corners[i][0], Corners[i][1], 2.0f}}};
			const auto relative = point - context.camera.offset;
			vec3d viewer;
			vm_vec_rotate(&viewer, &relative, &context.camera.orientation);
			const auto& p = context.nativeProjection.a1d;
			if (viewer.xyz.z <= 0.01f) {
				return true; // Card is behind the player, don't draw invalid vertices.
			}
			const float x = p[0] * viewer.xyz.x / viewer.xyz.z - p[8];
			const float y = p[5] * viewer.xyz.y / viewer.xyz.z - p[9];
			vertices[i] = {(x * 0.5f + 0.5f) * views.width, (0.5f - y * 0.5f) * views.height,
				Uv[i][0], Uv[i][1], {255, 255, 255, 255}};
		}
		if (std::any_of(vertices.begin(), vertices.end(), [](const auto& vertex) {
				return !std::isfinite(vertex.x) || !std::isfinite(vertex.y);
			})) {
			return false;
		}
		const float center = (vertices[0].x + vertices[3].x) / (2.0f * views.width);
		const float centerY = (vertices[0].y + vertices[3].y) / (2.0f * views.height);
		draw(context, views.color, views.width, views.height, 0, vertices);
		_seen.projectedCenters[pass.eyeIndex] = center;
		_seen.world[pass.eyeIndex] = center > 0.0f && center < 1.0f && centerY > 0.0f && centerY < 1.0f;
		return true;
	}

	bool drawPreparedHud(const dx::OpenXREyeSceneDraw::Context& context, dx::CompositionTarget& composition) const override
	{
		if (_active != &context || _composition != &composition) {
			return false;
		}
		const auto target = composition.writable(&context.pass.commands);
		const float left = target.width * 0.45f, right = target.width * 0.55f;
		const float top = target.height * 0.72f, bottom = target.height * 0.78f;
		const std::array<dx::BitmapDraw::Vertex, 4> panel{{
			{left, top, 0, 0, {255, 255, 255, 255}}, {right, top, 1, 0, {255, 255, 255, 255}},
			{left, bottom, 0, 1, {255, 255, 255, 255}}, {right, bottom, 1, 1, {255, 255, 255, 255}}
		}};
		draw(context, target.color, target.width, target.height, 1, panel);
		_seen.hud[context.pass.eyeIndex] = true;
		return true;
	}
private:
	struct Binding final : EyeBinding {
		explicit Binding(const PreparedProbeDraw& owner) : owner(owner) {}
		~Binding() override { owner._active = nullptr; owner._composition = nullptr; }
		const PreparedProbeDraw& owner;
	};

	void draw(const dx::OpenXREyeSceneDraw::Context& eye, D3D12_CPU_DESCRIPTOR_HANDLE color, UINT width, UINT height,
		UINT layer, const std::array<dx::BitmapDraw::Vertex, 4>& quad) const
	{
		const auto& pass = eye.pass;
		const dx::SwapChain::Recording native{&pass.commands, nullptr, color, pass.slot, width, height};
		const std::array<dx::BitmapDraw::Vertex, 6> triangles{{quad[0], quad[1], quad[2], quad[2], quad[1], quad[3]}};
		_samples.triangles(native, eye.upload, eye.descriptors, _assets, layer, triangles.data(), 6,
			{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)});
	}

	dx::BitmapDraw _samples;
	dx::TextureUpload _assets;
	ID3D12CommandQueue* _queue;
	mutable const dx::OpenXREyeSceneDraw::Context* _active = nullptr;
	mutable dx::CompositionTarget* _composition = nullptr;
	mutable Observations _seen;
};

// Private process-local stock preparation only. This sparse dispatch has
// allocation/property/bitmap hooks, no drawing, simulation, script or flip.
class StockPreparationScope {
public:
	StockPreparationScope() : _screen(std::move(gr_screen)) {}
	~StockPreparationScope()
	{
		if (_bitmaps) {
			bm_close();
		}
		if (_uniforms) {
			dx::releaseDevelopmentUniforms();
		}
		gr_screen = std::move(_screen);
		gr_texture_matrix = _texture;
		Shadow_quality = _shadow;
		High_dynamic_range = _hdr;
		Deferred_lighting = _deferred;
		Gr_motion_vectors_active = _motion;
	}
	void initialize(dx::NativeOpenXRPreparedRenderer::FixtureStorage& storage)
	{
		require(!Gr_inited && bmpman_count_bitmaps() < 0, "Stock packet fixture requires exclusive graphics preparation");
		gr_screen = {};
		gr_screen.mode = GraphicsAPI::Direct3D12;
		gr_screen.max_w = gr_screen.max_h = 512;
		gr_screen.rendering_to_texture = -1;
		gr_screen.gf_is_capable = [](gr_capability) { return false; };
		gr_screen.gf_push_debug_group = [](const char*) {};
		gr_screen.gf_pop_debug_group = [] {};
		gr_screen.gf_get_property = [](gr_property property, void* out) {
			if (!out || property != gr_property::UNIFORM_BUFFER_OFFSET_ALIGNMENT) {
				return false;
			}
			*static_cast<int*>(out) = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
			return true;
		};
		dx::installBufferHooks(gr_screen, storage.buffers());
		storage.bitmaps().install(gr_screen);
		dx::initializeDevelopmentUniforms();
		_uniforms = true;
		bm_init();
		_bitmaps = true;
		vm_matrix4_set_identity(&gr_texture_matrix);
		Shadow_quality = ShadowQuality::Disabled;
		High_dynamic_range = Deferred_lighting = Gr_motion_vectors_active = false;
	}
private:
	screen _screen;
	matrix4 _texture = gr_texture_matrix;
	ShadowQuality _shadow = Shadow_quality;
	bool _hdr = High_dynamic_range, _deferred = Deferred_lighting, _motion = Gr_motion_vectors_active;
	bool _bitmaps = false, _uniforms = false;
};

class PreparedStockProbe {
public:
	explicit PreparedStockProbe(const dx::NativeOpenXRBinding& binding)
		: _storage(binding), _renderer(binding, _storage)
	{
		_scope.initialize(_storage);
		const int worldTexture = bm_create(32, 2, 2, _worldPixels.data(), BMP_TEX_XPARENT);
		const int panelTexture = bm_create(32, 2, 2, _panelPixels.data(), BMP_TEX_XPARENT);
		require(worldTexture >= 0 && panelTexture >= 0, "Create stock checkerboard and retained HUD bitmaps");
		auto& bitmaps = _storage.bitmaps();
		bitmaps.beginPreload(&binding.graphicsQueue());
		require(bitmaps.preload(worldTexture, 0) && bitmaps.preload(panelTexture, 0), "Stage stock checkerboard and HUD once");
		bitmaps.endPreload();

		struct ModelVertex { float position[4], uv[4], normal[3], tangent[4]; };
		const ModelVertex quad[] = {
			{{-0.33f, 0.33f, 2, 1}, {0, 0, 0, 1}, {0, 0, -1}, {1, 0, 0, 1}},
			{{ 0.33f, 0.33f, 2, 1}, {1, 0, 0, 1}, {0, 0, -1}, {1, 0, 0, 1}},
			{{-0.33f,-0.33f, 2, 1}, {0, 1, 0, 1}, {0, 0, -1}, {1, 0, 0, 1}},
			{{ 0.33f,-0.33f, 2, 1}, {1, 1, 0, 1}, {0, 0, -1}, {1, 0, 0, 1}},
		};
		const std::array<std::uint16_t, 6> indices{0, 1, 2, 2, 1, 3};
		_mesh.stride = sizeof(ModelVertex);
		_mesh.layout.add_vertex_component(vertex_format_data::POSITION4, _mesh.stride, offsetof(ModelVertex, position));
		_mesh.layout.add_vertex_component(vertex_format_data::TEX_COORD4, _mesh.stride, offsetof(ModelVertex, uv));
		_mesh.layout.add_vertex_component(vertex_format_data::NORMAL, _mesh.stride, offsetof(ModelVertex, normal));
		_mesh.layout.add_vertex_component(vertex_format_data::TANGENT, _mesh.stride, offsetof(ModelVertex, tangent));
		_mesh.tex_buf.emplace_back();
		_mesh.tex_buf.front().n_verts = indices.size();
		_source.Vbuffer_handle = makeBuffer(quad, sizeof(quad));
		_source.Ibuffer_handle = makeBuffer(indices.data(), sizeof(indices));

		model_material model;
		model.set_texture_map(TM_BASE_TYPE, worldTexture);
		model.set_lighting(false);
		model.set_cull_mode(false);
		model.set_depth_mode(ZBUFFER_TYPE_FULL);
		model.set_blend_mode(ALPHA_BLEND_NONE);
		model.set_color(1.0f, 1.0f, 1.0f, 1.0f);
		model_draw_list stockQueue;
		stockQueue.init();
		stockQueue.add_buffer_draw(&model, &_source, &_mesh, 0, 0);
		stockQueue.init_render();

		// One already-rasterized HUD image and screen-space quad, not two
		// HUD layout/program evaluations. Geometry is native [0,1] clip Z.
		struct HudVertex { float position[3], uv[2]; };
		const HudVertex hud[] = {
			{{-0.10f, -0.44f, 0.5f}, {0, 0}}, {{ 0.10f,-0.44f,0.5f}, {1, 0}},
			{{-0.10f, -0.56f, 0.5f}, {0, 1}}, {{ 0.10f,-0.56f,0.5f}, {1, 1}},
		};
		dx::NativeOpenXRPreparedPacket::Primitive panel{};
		material_set_interface(&panel.state, panelTexture, true, 1.0f);
		panel.state.set_blend_mode(ALPHA_BLEND_PREMULTIPLIED);
		panel.layout.add_vertex_component(vertex_format_data::POSITION3, sizeof(HudVertex), offsetof(HudVertex, position));
		panel.layout.add_vertex_component(vertex_format_data::TEX_COORD2, sizeof(HudVertex), offsetof(HudVertex, uv));
		panel.topology = PRIM_TYPE_TRISTRIP;
		panel.buffer = makeBuffer(hud, sizeof(hud));
		panel.count = 4;
		vm_matrix4_set_identity(&panel.transform);
		dx::OpenXRStaticPreviewView view{};
		view.basePosition = vmd_zero_vector;
		view.baseOrientation = vmd_identity_matrix;
		view.retainedHud = std::move(panel);
		vm_matrix4_set_identity(&view.hudProjection);
		_packet = dx::captureNativeOpenXRStaticPreview(_renderer, stockQueue, std::move(view));
		require(static_cast<bool>(_packet), "Stock model queue failed immutable XR packet capture");
	}

	dx::NativeOpenXRSession::FrameResult render(dx::NativeOpenXRStockDraw& stock, dx::NativeOpenXRSession& session) const
	{
		return _packet->renderFrame(stock, session, 4'000'000);
	}

private:
	gr_buffer_handle makeBuffer(const void* data, std::size_t size)
	{
		auto& buffers = _storage.buffers();
		const int handle = buffers.create(dx::BufferStore::Usage::Static);
		buffers.replace(handle, size, data);
		return gr_buffer_handle(handle);
	}
	dx::NativeOpenXRPreparedRenderer::FixtureStorage _storage;
	std::array<std::uint32_t, 4> _worldPixels{0xff1821ff, 0xff3ced24, 0xffe75c16, 0xfff1ed2e};
	std::array<std::uint32_t, 4> _panelPixels{0xffffeeff, 0xff221c16, 0xff221c16, 0xffffeeff};
	StockPreparationScope _scope;
	dx::NativeOpenXRPreparedRenderer _renderer;
	indexed_vertex_source _source;
	vertex_buffer _mesh;
	std::unique_ptr<dx::NativeOpenXRPreparedPacket> _packet;
};

bool pollEvents(XrInstance instance, dx::NativeOpenXRSession& session, bool* ownedStopping = nullptr)
{
	for (unsigned i = 0; i < 128; ++i) {
		XrEventDataBuffer event{};
		event.type = XR_TYPE_EVENT_DATA_BUFFER;
		const auto result = xrPollEvent(instance, &event);
		if (result == XR_EVENT_UNAVAILABLE) {
			return true;
		}
		requireXr(result, "Poll OpenXR runtime event");
		if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
			return false;
		}
		if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
			const auto& change = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
			const bool stopping = change.session == session.session() && change.state == XR_SESSION_STATE_STOPPING &&
				session.running();
			requireXr(session.handleState(change), "Handle OpenXR runtime session state");
			if (ownedStopping && stopping) {
				*ownedStopping = true;
			}
		}
	}
	return true; // Yield after the bounded per-iteration queue drain.
}

void runFrames(XrInstance instance, XrSystemId system, const dx::NativeOpenXRBinding& binding, unsigned frameTarget,
	bool stockPacket)
{
	std::optional<PreparedProbeDraw> fixture;
	std::optional<PreparedStockProbe> captured;
	if (stockPacket) { captured.emplace(binding); } else { fixture.emplace(binding); }
	dx::NativeOpenXRStockDraw stock(binding);
	dx::NativeOpenXRSceneActor actor(binding, stock, {});
	dx::NativeOpenXREyeRenderer renderer(binding, actor);
	dx::NativeOpenXRSession session(instance, system, binding, renderer,
		{dx::NativeOpenXRSceneActor::RgbaFormat, dx::NativeOpenXRSceneActor::BgraFormat});
	std::puts("OpenXR: look straight ahead; optionally confirm the expected checkerboard and HUD marker in the headset.");
	unsigned submitted = 0, inViewDraws = 0, disparities = 0;
	const auto deadline = Clock::now() + 33s;
	while (submitted < frameTarget && Clock::now() < deadline && !session.terminal()) {
		require(pollEvents(instance, session), "OpenXR runtime lost the instance");
		if (!session.running()) {
			std::this_thread::sleep_for(5ms);
			continue;
		}
		if (fixture) { fixture->resetObservations(); }
		const auto result = captured ? captured->render(stock, session) :
			stock.renderFrame(session, {*fixture, std::nullopt}, 4'000'000);
		if (XR_FAILED(result.status)) {
			if (renderer.graphicsFailed()) {
				dx::check(renderer.lastError(), "Submit native OpenXR eye commands");
			}
			requireXr(result.status, "Render actual OpenXR native stereo frame");
		}
		if (actor.lastError()) {
			std::rethrow_exception(actor.lastError());
		}
		if (result.submittedLayer) {
			++submitted;
			if (fixture) {
				const auto& seen = fixture->observations();
				require(seen.hud[0] && seen.hud[1], "OpenXR submitted a frame without both retained HUD draws");
				if (seen.world[0] && seen.world[1]) {
					++inViewDraws;
					if (std::abs(seen.projectedCenters[0] - seen.projectedCenters[1]) > 0.0001f) {
						++disparities;
					}
				}
			}
		}
	}
	const bool terminal = session.terminal();
	const bool wasRunning = session.running();
	bool stopped = false;
	const auto requestExit = session.running() ? xrRequestExitSession(session.session()) : XR_SUCCESS;
	if (requestExit == XR_SUCCESS) {
		const auto exitDeadline = Clock::now() + 5s;
		while (session.running() && Clock::now() < exitDeadline) {
			require(pollEvents(instance, session, &stopped), "OpenXR runtime lost the instance during exit");
			std::this_thread::sleep_for(5ms);
		}
	}
	requireXr(requestExit, "Request graceful OpenXR session exit");
	require(!terminal, "OpenXR session became terminal before controlled exit");
	require(wasRunning && stopped && !session.running(), "OpenXR runtime did not acknowledge STOPPING within five seconds");
	if (captured) {
		std::printf("Native OpenXR: %u compositor layers submitted using one captured stock model/HUD packet\n", submitted);
		require(submitted >= frameTarget, "Required compositor submissions using the stock packet were not recorded");
	} else {
		std::printf("Native OpenXR: %u projection layers submitted, %u recorded the checkerboard in view for both eyes, %u had different CPU eye projections\n",
			submitted, inViewDraws, disparities);
		require(submitted >= frameTarget && inViewDraws != 0 && disparities != 0,
			"Required compositor submissions and per-eye checkerboard recordings with distinct CPU projections were not recorded");
	}
}

void checkDiagnostics(ID3D12InfoQueue& queue)
{
	require(queue.GetNumMessagesDiscardedByMessageCountLimit() == 0, "D3D12 OpenXR debug messages overflowed");
	const auto count = queue.GetNumStoredMessages();
	for (UINT64 i = 0; i < count; ++i) {
		SIZE_T bytes = 0;
		dx::check(queue.GetMessage(i, nullptr, &bytes), "Measure D3D12 OpenXR debug message");
		std::vector<std::uint8_t> data(bytes);
		auto* message = reinterpret_cast<D3D12_MESSAGE*>(data.data());
		dx::check(queue.GetMessage(i, message, &bytes), "Read D3D12 OpenXR debug message");
		if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
			throw std::runtime_error(message->pDescription);
		}
	}
}

} // namespace

int main(int argc, char** argv)
{
	try {
		bool debug = false, stockPacket = false;
		unsigned frames = 60;
		for (int i = 1; i < argc; ++i) {
			const std::string_view option = argv[i];
			if (option == "--debug") {
				debug = true;
			} else if (option == "--stock-packet") {
				stockPacket = true;
			} else if (option == "--frames" && i + 1 < argc) {
				const std::string value = argv[++i];
				std::size_t end = 0;
				const auto count = std::stoul(value, &end);
				require(end == value.size() && count >= 2 && count <= 360,
					"OpenXR validation requires --frames between 2 and 360");
				frames = static_cast<unsigned>(count);
			} else {
				throw std::invalid_argument("Usage: fso_dx12_openxr_probe [--debug] [--stock-packet] [--frames 2..360]");
			}
		}
		ProbeWatchdog watchdog;
		XrInstanceOwner instance;
		createInstance(instance);
		XrSystemGetInfo systemInfo{};
		systemInfo.type = XR_TYPE_SYSTEM_GET_INFO;
		systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
		XrSystemId system = XR_NULL_SYSTEM_ID;
		requireXr(xrGetSystem(instance.handle, &systemInfo, &system), "Find an active OpenXR headset");
		const auto requirements = dx::NativeOpenXRRequirements::query(instance.handle, system, xrGetInstanceProcAddr);
		auto device = createRuntimeDevice(requirements, debug);
		ComPtr<ID3D12InfoQueue> diagnostics;
		if (debug) {
			dx::check(device.gpu.As(&diagnostics), "Query D3D12 OpenXR debug queue");
		}
		{
			dx::NativeOpenXRBinding binding(requirements, device);
			runFrames(instance.handle, system, binding, frames, stockPacket);
		}
		requireXr(instance.close(), "Destroy private OpenXR probe instance");
		if (diagnostics) {
			checkDiagnostics(*diagnostics.Get());
		}
		dx::check(device.gpu->GetDeviceRemovedReason(), "Confirm the OpenXR graphics device was not removed");
		std::puts("PASS: private native DX12 OpenXR recording and submission validation (controlled fixture assets; not gameplay VR)");
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "D3D12 OpenXR probe: %s\n", error.what());
		return 1;
	}
}
