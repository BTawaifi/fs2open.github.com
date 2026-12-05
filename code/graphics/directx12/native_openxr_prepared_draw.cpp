#include "native_openxr_prepared_draw.h"

#include "graphics/matrix.h"
#include "engine_model_transforms.h"
#include "lighting/lighting.h"
#include "math/vecmat.h"
#include "shader_pack.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace graphics::directx12 {
namespace {

bool sameIdentity(IUnknown& a, IUnknown& b) noexcept
{
	Microsoft::WRL::ComPtr<IUnknown> lhs, rhs;
	return &a == &b || (SUCCEEDED(a.QueryInterface(IID_PPV_ARGS(lhs.GetAddressOf()))) &&
		SUCCEEDED(b.QueryInterface(IID_PPV_ARGS(rhs.GetAddressOf()))) && lhs.Get() == rhs.Get());
}

EngineForwardModels::ShaderPair shaders(StockShader id)
{
	const auto pair = embeddedStockShader(id);
	if (!pair) {
		throw std::runtime_error("OpenXR prepared draw requires the embedded stock shader pack");
	}
	return {pair.vertex, pair.pixel};
}

template <typename T>
bool finiteValues(const T& value) noexcept
{
	return std::all_of(std::begin(value.a1d), std::end(value.a1d), [](float v) { return std::isfinite(v); });
}

bool viewHasOrthonormalAxes(const matrix4& view) noexcept
{
	if (!finiteValues(view) || view.vec.rvec.xyzw.w != 0.0f || view.vec.uvec.xyzw.w != 0.0f ||
		view.vec.fvec.xyzw.w != 0.0f || view.vec.pos.xyzw.w != 1.0f) {
		return false;
	}
	const auto r = vm_vec4_to_vec3(view.vec.rvec);
	const auto u = vm_vec4_to_vec3(view.vec.uvec);
	const auto f = vm_vec4_to_vec3(view.vec.fvec);
	constexpr float eps = 0.001f;
	// A stock view may include a handedness reflection; either orthonormal
	// basis has transpose equal to inverse.
	return std::abs(vm_vec_dot(&r, &r) - 1.0f) < eps && std::abs(vm_vec_dot(&u, &u) - 1.0f) < eps &&
		std::abs(vm_vec_dot(&f, &f) - 1.0f) < eps && std::abs(vm_vec_dot(&r, &u)) < eps &&
		std::abs(vm_vec_dot(&r, &f)) < eps && std::abs(vm_vec_dot(&u, &f)) < eps;
}

bool validCamera(const vec3d& position, const matrix& orientation) noexcept
{
	const auto& axes = orientation.vec;
	vec3d cross;
	vm_vec_cross(&cross, &axes.rvec, &axes.uvec);
	return finiteValues(position) && finiteValues(orientation) &&
		std::abs(vm_vec_dot(&axes.rvec, &axes.rvec) - 1.0f) < 0.01f &&
		std::abs(vm_vec_dot(&axes.uvec, &axes.uvec) - 1.0f) < 0.01f &&
		std::abs(vm_vec_dot(&axes.fvec, &axes.fvec) - 1.0f) < 0.01f &&
		vm_vec_dot(&cross, &axes.fvec) > 0.99f;
}

// Clip state is in logical gr_screen units; the composition extent is
// physical and can differ on HiDPI. Round outward as the bridge scissor does.
std::optional<D3D12_BOX> titleCrop(const screen& layout, UINT width, UINT height, UINT bandHeight) noexcept
{
	const auto logicalW = static_cast<std::int64_t>(layout.max_w);
	const auto logicalH = static_cast<std::int64_t>(layout.max_h);
	const auto left = static_cast<std::int64_t>(layout.offset_x) + layout.clip_left;
	const auto top = static_cast<std::int64_t>(layout.offset_y) + layout.clip_top;
	const auto right = left + layout.clip_width;
	const auto bottom = top + bandHeight;
	if (logicalW <= 0 || logicalH <= 0 || !width || !height || !bandHeight || layout.clip_height <= 0 ||
		bandHeight > static_cast<UINT>(layout.clip_height) || left < 0 || top < 0 || right <= left ||
		right > logicalW || bottom > logicalH) {
		return std::nullopt;
	}
	const auto edge = [](std::int64_t p, std::int64_t logical, UINT physical, bool upper) {
		return static_cast<UINT>((p * physical + (upper ? logical - 1 : 0)) / logical);
	};
	const D3D12_BOX crop{edge(left, logicalW, width, false), edge(top, logicalH, height, false), 0,
		edge(right, logicalW, width, true), edge(bottom, logicalH, height, true), 1};
	const auto w = crop.right - crop.left;
	const auto h = crop.bottom - crop.top;
	if (!w || !h || w > 1024 || h > 128) {
		return std::nullopt;
	}
	return crop;
}

D3D12_RESOURCE_BARRIER titleBarrier(ID3D12Resource* image, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return barrier;
}

D3D12_TEXTURE_COPY_LOCATION wholeTitleImage(ID3D12Resource* image) noexcept
{
	D3D12_TEXTURE_COPY_LOCATION location{};
	location.pResource = image;
	location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	return location;
}

matrix4 viewMatrix(const vec3d& basePosition, const matrix& baseOrientation, const OpenXRTrackingInfo::OpenXREyeInfo& eye)
{
	vec3d offset;
	vm_vec_unrotate(&offset, &eye.offset, &baseOrientation);
	const auto position = basePosition + offset;
	auto orient = eye.orientation * baseOrientation;
	// Same handedness and transpose as graphics/matrix.cpp's stock view.
	vm_vec_scale(&orient.vec.fvec, -1.0f);
	vec3d translation;
	vec3d negativePosition;
	vm_vec_copy_scale(&negativePosition, &position, -1.0f);
	vm_vec_rotate(&translation, &negativePosition, &orient);
	matrix inverse;
	vm_copy_transpose(&inverse, &orient);
	matrix4 view;
	vm_matrix4_set_transform(&view, &inverse, &translation);
	return view;
}

class Matrices {
public:
	Matrices(const matrix4& mv, const matrix4& projection)
		: _previousView(gr_model_view_matrix), _previousProjection(gr_projection_matrix)
	{
		gr_model_view_matrix = mv;
		gr_projection_matrix = projection;
	}
	~Matrices()
	{
		gr_model_view_matrix = _previousView;
		gr_projection_matrix = _previousProjection;
	}
private:
	matrix4 _previousView, _previousProjection;
};

} // namespace

struct NativeOpenXRPreparedRenderer::State {
	struct Binding final : PreparedOpenXRGameDraw::EyeBinding {
		explicit Binding(State& owner) : _owner(owner) {}
		~Binding() override
		{
			_owner.uniforms.clearBindings();
			_owner.transforms.clear();
			_owner.activeBatch = nullptr;
			_owner.context = nullptr;
			_owner.composition = nullptr;
			_owner.recording = {};
		}
	private:
		State& _owner;
	};

	State(EngineFrameBridge* host, const NativeOpenXRBinding& binding, BufferStore& geometry, EngineBitmaps& textures)
		: bridge(host), device(&binding.device()), queue(&binding.graphicsQueue()), buffers(geometry), bitmaps(textures),
		  uniformStaging(device.Get()), uniforms(uniformStaging),
		  uniformHandle(uniformStaging.create(BufferStore::Usage::Streaming)),
		  hudQuad(uniformStaging.create(BufferStore::Usage::Streaming)),
		  primitive(device.Get(), shaders(StockShader::DefaultMaterial).vertex, shaders(StockShader::DefaultMaterial).pixel),
		  models(device.Get(), buffers, uniforms, bitmaps, shaders(StockShader::ForwardDiffuse),
			shaders(StockShader::ForwardDiffuseHdr), shaders(StockShader::ForwardLit), shaders(StockShader::ForwardLitHdr),
			[this]() -> std::optional<EngineForwardModels::Frame> {
				if (!context || composition) {
					return std::nullopt;
				}
				const auto targets = context->scene.sceneGeometryViews(recording.commands);
				const auto& pass = context->pass;
				return EngineForwardModels::Frame{recording, context->upload, context->descriptors,
					{targets.color, targets.depth, pass.viewport, pass.scissor, {}, {}},
					SceneTargets::colorFormat(SceneTargets::Color::Scene), SceneTargets::DepthFormat,
					EngineForwardModels::ClipDepth::ZeroToOne, modelWinding};
			}, &transforms)
	{
		// Private, sparse C++ dispatch. Only these two stock commands install;
		// no desktop frame/deferred/flip/setup entry can be invoked here.
		uniforms.install(dispatch);
		models.install(dispatch);
	}

	EngineFrameBridge* bridge;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
	BufferStore& buffers;
	EngineBitmaps& bitmaps;
	BufferStore uniformStaging;
	EngineUniforms uniforms;
	int uniformHandle, hudQuad;
	DefaultMaterialPass primitive;
	EngineModelTransforms transforms;
	const std::vector<matrix4>* activeBatch = nullptr;
	EngineForwardModels models;
	screen dispatch{};
	const OpenXREyeSceneDraw::Context* context = nullptr;
	CompositionTarget* composition = nullptr;
	SwapChain::Recording recording{};
	BOOL modelWinding = TRUE, primitiveWinding = TRUE;
	bool linear = false;
	std::shared_ptr<TextureUpload> desktopHudTexture;
	UINT desktopHudWidth = 0, desktopHudHeight = 0;
	std::shared_ptr<NativeOpenXRDesktopHud> desktopHudRecording;
	ID3D12GraphicsCommandList* hudList = nullptr;
};

bool NativeOpenXRPreparedRenderer::idle(const EngineFrameBridge& bridge) noexcept
{
	return bridge._phase == EngineFrameBridge::Phase::Idle && !bridge._viewport.activeFrame() &&
		!bridge._deferredGeometry && !bridge._bitmapTarget && !bridge._shadowWriting;
}

NativeOpenXRPreparedRenderer::NativeOpenXRPreparedRenderer(EngineFrameBridge& bridge, const NativeOpenXRBinding& binding)
{
	const auto& desktopDevice = bridge._viewport.device();
	if (!idle(bridge) || !desktopDevice.gpu || !desktopDevice.graphicsQueue || !bridge._primitives ||
		!sameIdentity(*desktopDevice.gpu.Get(), binding.device()) ||
		!sameIdentity(*desktopDevice.graphicsQueue.Get(), binding.graphicsQueue())) {
		throw std::invalid_argument("OpenXR stock packet must use the idle bridge's exact graphics device and queue");
	}
	_state = std::make_unique<State>(&bridge, binding, bridge._primitives->buffers(), bridge._primitives->bitmaps());
	_state->modelWinding = bridge._options.modelFrontCounterClockwise;
	_state->primitiveWinding = bridge._options.primitiveFrontCounterClockwise;
}

NativeOpenXRPreparedRenderer::NativeOpenXRPreparedRenderer(const NativeOpenXRBinding& binding, FixtureStorage& fixture)
{
	if (!sameIdentity(*fixture._device.Get(), binding.device()) ||
		!sameIdentity(*fixture._queue.Get(), binding.graphicsQueue())) {
		throw std::invalid_argument("OpenXR fixture storage must share the validated native device and graphics queue");
	}
	_state = std::make_unique<State>(nullptr, binding, fixture.buffers(), fixture.bitmaps());
}

std::unique_ptr<NativeOpenXRBinding> NativeOpenXRPreparedRenderer::bindIdleGameBridge(EngineFrameBridge& bridge,
	const NativeOpenXRRequirements& requirements)
{
	const auto& game = bridge._viewport.device();
	if (!idle(bridge) || !game.factory || !game.gpu || !game.graphicsQueue) {
		throw std::runtime_error("OpenXR preview needs an idle native DX12 game renderer");
	}
	const auto adapter = requirements.findAdapter(*game.factory.Get());
	DXGI_ADAPTER_DESC1 desc{};
	check(adapter->GetDesc1(&desc), "Query the OpenXR preview adapter");
	if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
		throw std::runtime_error("The OpenXR preview needs a physical adapter, not D3D12 WARP");
	}
	return std::make_unique<NativeOpenXRBinding>(requirements, game);
}

bool NativeOpenXRPreparedRenderer::gameBridgeIdle() const noexcept
{
	return _state->bridge && idle(*_state->bridge);
}

bool NativeOpenXRPreparedRenderer::missionCaptureAvailable() const noexcept
{
	auto* bridge = _state->bridge;
	return bridge && !_state->context && bridge->_phase == EngineFrameBridge::Phase::Scene && !bridge->_skipped &&
		!bridge->_bitmapTarget && !bridge->_shadowWriting && !bridge->_viewport.hdr10Active() &&
		bridge->_viewport.activeFrame();
}

std::optional<NativeOpenXRPreparedRenderer::MissionFrame> NativeOpenXRPreparedRenderer::captureMissionFrame()
{
	if (!missionCaptureAvailable()) {
		return std::nullopt;
	}
	auto& bridge = *_state->bridge;
	return MissionFrame{bridge._viewport.transientUpload().ticket(), bridge._sceneTone};
}

std::optional<std::uint64_t> NativeOpenXRPreparedRenderer::missionBufferRevision(int handle) const noexcept
{
	return _state->buffers.staticRevision(handle);
}

bool NativeOpenXRPreparedRenderer::beginDesktopMissionTimeHud(
	const std::shared_ptr<const FrameUpload::Ticket>& worldTicket)
{
	auto& state = *_state;
	auto* bridge = state.bridge;
	if (!bridge || !worldTicket || state.desktopHudRecording || state.context ||
		bridge->_phase != EngineFrameBridge::Phase::Composition || bridge->_bitmapTarget ||
		bridge->_viewport.hdr10Active() || !embeddedStockShader(StockShader::PrivateXrHudMrt)) {
		return false;
	}
	const auto active = bridge->_viewport.activeComposition();
	if (!active || !active->commands || !active->color || !active->rtv.ptr || !active->width || !active->height ||
		active->width > 2560 || active->height > 1600 ||
		active->color->GetDesc().Format != CompositionTarget::Format) {
		return false;
	}
	auto& upload = bridge->_viewport.transientUpload();
	if (!upload.owns(worldTicket) || worldTicket->state != FrameUpload::SubmissionState::Recording) {
		return false;
	}
	if (!state.desktopHudTexture || state.desktopHudWidth != active->width || state.desktopHudHeight != active->height) {
		state.desktopHudTexture = std::make_shared<TextureUpload>(state.device.Get(), active->width,
			active->height, 1, 1, CompositionTarget::Format, true);
		state.desktopHudWidth = active->width;
		state.desktopHudHeight = active->height;
	}
	auto panel = std::make_shared<NativeOpenXRDesktopHud>();
	panel->_coverage = state.desktopHudTexture;
	panel->_desktopTicket = worldTicket;
	panel->_width = active->width;
	panel->_height = active->height;
	const auto aux = panel->_coverage->beginRendering(active->commands, upload);
	if (!bridge->_primitives->beginHudCapture({active->commands, &upload, worldTicket, active->rtv, aux})) {
		panel->_coverage->endRendering(active->commands);
		const auto depth = bridge->_viewport.activeCompositionDepth();
		active->commands->OMSetRenderTargets(1, &active->rtv, FALSE, depth.ptr ? &depth : nullptr);
		return false;
	}
	constexpr float transparent[4]{};
	active->commands->ClearRenderTargetView(aux, transparent, 0, nullptr);
	state.hudList = active->commands;
	state.desktopHudRecording = std::move(panel);
	return true;
}

std::shared_ptr<const NativeOpenXRDesktopHud> NativeOpenXRPreparedRenderer::endDesktopMissionTimeHud() noexcept
{
	auto& state = *_state;
	auto panel = std::exchange(state.desktopHudRecording, {});
	auto* list = std::exchange(state.hudList, nullptr);
	if (!panel || !list || !state.bridge) {
		return nullptr;
	}
	auto& bridge = *state.bridge;
	const auto keep = bridge._primitives->endHudCapture();
	try {
		const auto active = bridge._viewport.activeComposition();
		if (active && active->commands == list && bridge._viewport.transientUpload().owns(panel->_desktopTicket) &&
			panel->_desktopTicket->state == FrameUpload::SubmissionState::Recording) {
			panel->_coverage->endRendering(list);
			const auto depth = bridge._viewport.activeCompositionDepth();
			list->OMSetRenderTargets(1, &active->rtv, FALSE, depth.ptr ? &depth : nullptr);
			return keep ? std::move(panel) : nullptr;
		}
	} catch (...) {
		// If the active pass moved, omit this optional panel.
	}
	// Any change of command list invalidates this layer. Never read or
	// reuse an auxiliary texture recorded against a different command list.
	panel->_coverage->abandonRendering();
	state.desktopHudTexture.reset();
	return nullptr;
}

void NativeOpenXRPreparedRenderer::releaseDesktopMissionTimeHud() noexcept
{
	endDesktopMissionTimeHud();
	_state->desktopHudTexture.reset(); // FrameUpload still retains accepted GPU uses.
}

std::shared_ptr<const NativeOpenXRTitlePanel> NativeOpenXRPreparedRenderer::captureDesktopTitle(UINT logicalBandHeight,
	std::shared_ptr<const NativeOpenXRTitlePanel> cached)
{
	auto& state = *_state;
	auto* bridge = state.bridge;
	if (!bridge || state.context || bridge->_phase != EngineFrameBridge::Phase::Composition || bridge->_bitmapTarget ||
		bridge->_viewport.hdr10Active()) {
		return nullptr;
	}
	const auto source = bridge->_viewport.activeComposition();
	if (!source || !source->commands || !source->color || !source->rtv.ptr) {
		return nullptr;
	}
	auto desc = source->color->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Format != CompositionTarget::Format ||
		desc.Width != source->width || desc.Height != source->height || desc.MipLevels != 1 ||
		desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0) {
		return nullptr;
	}
	const auto rect = titleCrop(bridge->_dispatch, source->width, source->height, logicalBandHeight);
	if (!rect) {
		return nullptr;
	}

	auto& upload = bridge->_viewport.transientUpload();
	if (cached && cached->_desktopTicket && cached->_sourceWidth == source->width &&
		cached->_sourceHeight == source->height && cached->_source.left == rect->left && cached->_source.top == rect->top &&
		cached->_source.right == rect->right && cached->_source.bottom == rect->bottom &&
		(cached->_desktopTicket->state == FrameUpload::SubmissionState::Submitted ||
			upload.owns(cached->_desktopTicket))) {
		return cached; // Same title/geometry. Do not copy it again.
	}

	auto panel = std::make_shared<NativeOpenXRTitlePanel>();
	panel->_source = *rect;
	panel->_sourceWidth = source->width;
	panel->_sourceHeight = source->height;
	desc.Width = rect->right - rect->left;
	desc.Height = rect->bottom - rect->top;
	desc.Flags = D3D12_RESOURCE_FLAG_NONE;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	check(state.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(panel->_image.GetAddressOf())), "Allocate private stock briefing title crop");
	panel->_desktopTicket = upload.ticket();
	upload.retain(source->color);
	upload.retain(panel->_image.Get());
	const auto depth = bridge->_viewport.activeCompositionDepth();
	auto* list = source->commands;
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto read = titleBarrier(source->color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->ResourceBarrier(1, &read);
	const auto src = wholeTitleImage(source->color);
	const auto dst = wholeTitleImage(panel->_image.Get());
	list->CopyTextureRegion(&dst, 0, 0, 0, &src, &*rect);
	const D3D12_RESOURCE_BARRIER restore[]{
		titleBarrier(source->color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		titleBarrier(panel->_image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
	};
	list->ResourceBarrier(2, restore);
	list->OMSetRenderTargets(1, &source->rtv, FALSE, depth.ptr ? &depth : nullptr);
	return panel;
}

NativeOpenXRPreparedRenderer::~NativeOpenXRPreparedRenderer() = default;

std::unique_ptr<PreparedOpenXRGameDraw::EyeBinding> NativeOpenXRPreparedRenderer::bind(
	const OpenXREyeSceneDraw::Context& context, CompositionTarget* composition, bool linear) const
{
	auto& state = *_state;
	const auto& pass = context.pass;
	Microsoft::WRL::ComPtr<ID3D12Device> commandDevice;
	if (state.context || (state.bridge && !idle(*state.bridge)) || !pass.queue || !sameIdentity(*pass.queue, *state.queue.Get()) ||
		pass.commands.GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		FAILED(pass.commands.GetDevice(IID_PPV_ARGS(commandDevice.GetAddressOf()))) ||
		!sameIdentity(*commandDevice.Get(), *state.device.Get()) ||
		pass.slot >= NativeOpenXREyeRenderer::SlotCount || pass.eyeIndex >= 2 ||
		!pass.eye.target.width || !pass.eye.target.height || context.scene.width() != pass.eye.target.width ||
		context.scene.height() != pass.eye.target.height) {
		return nullptr;
	}

	auto scope = std::make_unique<State::Binding>(state);
	state.context = &context;
	state.composition = composition;
	state.linear = linear && !composition;
	state.recording = {&pass.commands, nullptr, {}, pass.slot, pass.eye.target.width, pass.eye.target.height};
	// Frames are owned by the XR scene actor. Validate we're borrowing an
	// already active eye target, never start or advance any game/desktop phase.
	if (composition) {
		const auto writable = composition->writable(&pass.commands);
		if (!writable.image || !writable.color.ptr || writable.width != pass.eye.target.width ||
			writable.height != pass.eye.target.height) {
			return nullptr;
		}
		state.recording.color = writable.image;
		state.recording.rtv = writable.color;
	} else {
		state.recording.rtv = context.scene.sceneGeometryViews(&pass.commands).color;
		if (!state.recording.rtv.ptr) {
			return nullptr;
		}
	}
	return scope;
}

std::optional<NativeOpenXRPreparedPacket::DirectionalLighting> NativeOpenXRPreparedPacket::DirectionalLighting::capture(
	const graphics::model_uniform_data& desktop, const Source* expectedSuns, std::size_t count) noexcept
{
	if ((count && !expectedSuns) || count > graphics::MAX_UNIFORM_LIGHTS || desktop.n_lights != static_cast<int>(count) ||
		!viewHasOrthonormalAxes(desktop.viewMatrix) || !finiteValues(desktop.ambientFactor) ||
		!finiteValues(desktop.diffuseFactor) || !finiteValues(desktop.emissionFactor) || !std::isfinite(desktop.defaultGloss)) {
		return std::nullopt;
	}
	DirectionalLighting lights;
	lights._count = count;
	std::array<bool, graphics::MAX_UNIFORM_LIGHTS> matched{};
	const auto r = vm_vec4_to_vec3(desktop.viewMatrix.vec.rvec);
	const auto u = vm_vec4_to_vec3(desktop.viewMatrix.vec.uvec);
	const auto f = vm_vec4_to_vec3(desktop.viewMatrix.vec.fvec);
	for (std::size_t i = 0; i < lights._count; ++i) {
		const auto& sun = desktop.lights[i];
		const auto direction = vm_vec4_to_vec3(sun.position);
		const auto squaredLength = vm_vec_dot(&direction, &direction);
		if (sun.light_type != LT_DIRECTIONAL || sun.position.xyzw.w != 0.0f ||
			!std::isfinite(squaredLength) || squaredLength <= 1.0e-12f || !finiteValues(sun.diffuse_color)) {
			return std::nullopt;
		}
		// Stock light.cpp packed R_desktop * -worldSun, with W=0.
		// Undo just the orthonormal basis, not the camera translation.
		const vec3d worldDirection{{{vm_vec_dot(&r, &direction), vm_vec_dot(&u, &direction), vm_vec_dot(&f, &direction)}}};
		bool hasMatch = false;
		// Forward queue order can differ by light intensity. Validate a
		// one-for-one set without changing the stock shader's slot order.
		for (std::size_t j = 0; j < count && !hasMatch; ++j) {
			const auto& expected = expectedSuns[j];
			const auto lengthSquared = vm_vec_dot(&expected.towardSun, &expected.towardSun);
			const auto delta = worldDirection - expected.towardSun;
			if (!matched[j] && std::isfinite(lengthSquared) && lengthSquared > 1.0e-12f &&
				vm_vec_dot(&delta, &delta) <= lengthSquared * 0.000004f && finiteValues(expected.rgb) &&
				sun.diffuse_color.xyz.x == expected.rgb.xyz.x && sun.diffuse_color.xyz.y == expected.rgb.xyz.y &&
				sun.diffuse_color.xyz.z == expected.rgb.xyz.z) {
				matched[j] = hasMatch = true;
			}
		}
		if (!hasMatch) {
			return std::nullopt; // Reject stale or unrelated constants even if the count matches.
		}
		lights._worldDirections[i] = worldDirection;
	}
	return lights;
}

bool NativeOpenXRPreparedPacket::DirectionalLighting::setEyeSpace(graphics::model_uniform_data& constants,
	const matrix4& eyeView) const noexcept
{
	if (constants.n_lights != static_cast<int>(_count) || !viewHasOrthonormalAxes(eyeView)) {
		return false;
	}
	for (std::size_t i = 0; i < _count; ++i) {
		auto& sun = constants.lights[i];
		if (sun.light_type != LT_DIRECTIONAL || sun.position.xyzw.w != 0.0f) {
			return false;
		}
		vec3d direction;
		vm_vec_transform(&direction, &_worldDirections[i], &eyeView, false);
		if (!finiteValues(direction)) {
			return false;
		}
		sun.position = {{{direction.xyz.x, direction.xyz.y, direction.xyz.z, 0.0f}}};
	}
	return true;
}

NativeOpenXRSession::FrameResult NativeOpenXRPreparedPacket::renderFrame(NativeOpenXRStockDraw& stock,
	NativeOpenXRSession& session, XrDuration imageWaitBudget) const noexcept
{
	if (!validCamera(_data.basePosition, _data.baseOrientation)) {
		return {XR_ERROR_VALIDATION_FAILURE, false};
	}
	return stock.renderFrame(session, {*this, _data.tone}, imageWaitBudget);
}

std::unique_ptr<PreparedOpenXRGameDraw::EyeBinding> NativeOpenXRPreparedPacket::bindExternalEye(
	const OpenXREyeSceneDraw::Context& context, CompositionTarget* composition) const
{
	return _renderer.bind(context, composition, _data.tone.has_value());
}

bool NativeOpenXRPreparedPacket::drawPreparedWorld(const OpenXREyeSceneDraw::Context& context) const
{
	auto& state = *_renderer._state;
	if (state.context != &context || state.composition) {
		return false;
	}
	const auto view = viewMatrix(_data.basePosition, _data.baseOrientation, context.camera);
	for (const auto& primitive : _data.worldPrimitives) {
		matrix4 modelView;
		vm_matrix4_x_matrix4(&modelView, &view, &primitive.transform);
		if (!recordPrimitive(primitive, modelView, context.nativeProjection)) {
			return false;
		}
	}

	for (const auto& model : _data.worldModels) {
		const auto& material = model.state;
		if (!model.source || !model.mesh || material.is_lit() != model.directionalLighting.has_value() ||
			material.is_deferred() || material.is_batched() != static_cast<bool>(model.batchRows) ||
			material.is_shadow_casting() || material.is_shadow_receiving() || material.get_hull_optics() ||
			material.is_fogged() || material.get_animated_effect() >= 0 || material.get_velocity_output() ||
			model.constants.warp_active || model.constants.use_clip_plane || material.is_hdr() != state.linear ||
			!finiteValues(model.constants.modelMatrix)) {
			return false;
		}
		auto constants = model.constants;
		if (model.batchRows) {
			if (model.batchRows->empty() || constants.buffer_matrix_offset != 0 || constants.prev_transform_stride != 0) {
				return false;
			}
			if (state.activeBatch != model.batchRows.get()) {
				state.transforms.update(model.batchRows->data(), model.batchRows->size() * sizeof(matrix4));
				state.activeBatch = model.batchRows.get();
			}
		}
		if (model.directionalLighting && !model.directionalLighting->setEyeSpace(constants, view)) {
			return false;
		}
		constants.viewMatrix = view;
		constants.projMatrix = context.nativeProjection;
		vm_matrix4_x_matrix4(&constants.modelViewMatrix, &view, &constants.modelMatrix);
		state.uniformStaging.replace(state.uniformHandle, sizeof(constants), &constants);
		state.dispatch.gf_bind_uniform_buffer(uniform_block_type::ModelData, 0, sizeof(constants),
			gr_buffer_handle(state.uniformHandle));
		auto materialCopy = material;
		auto sourceCopy = *model.source;
		// The installed stock forward callback only reads this mesh; copying
		// vertex_buffer would shallow-copy its owned poly_list.
		state.dispatch.gf_render_model(&materialCopy, &sourceCopy, const_cast<vertex_buffer*>(model.mesh), model.group);
	}
	return true;
}

bool NativeOpenXRPreparedPacket::drawPreparedHud(const OpenXREyeSceneDraw::Context& context,
	CompositionTarget& composition) const
{
	const auto& state = *_renderer._state;
	if (state.context != &context || state.composition != &composition) {
		return false;
	}
	if (_data.retainedHud) {
		const auto& panel = *_data.retainedHud;
		if (panel.state.get_texture_map(TM_BASE_TYPE) < 0 ||
			panel.state.get_blend_mode() != ALPHA_BLEND_PREMULTIPLIED ||
			panel.state.get_depth_mode() != ZBUFFER_TYPE_NONE || panel.state.is_stencil_enabled() ||
			!recordPrimitive(panel, panel.transform, _data.hudProjection)) {
			return false;
		}
	}
	copyDesktopTitle(context, composition);
	blendDesktopMissionTimeHud(context, composition);
	return true;
}

void NativeOpenXRPreparedPacket::copyDesktopTitle(const OpenXREyeSceneDraw::Context& context,
	CompositionTarget& composition) const
{
	const auto& title = _data.desktopTitle;
	if (!title || !title->_desktopTicket ||
		title->_desktopTicket->state != FrameUpload::SubmissionState::Submitted) {
		return;
	}
	auto& list = context.pass.commands;
	const auto target = composition.writable(&list);
	const auto panel = title->_image->GetDesc();
	const auto w = static_cast<UINT>(panel.Width);
	const auto h = panel.Height;
	if (!w || !h || w > target.width || h > target.height / 3 ||
		panel.Format != CompositionTarget::Format || !target.image || target.image == title->_image.Get()) {
		return; // Optional strip: never crop or distort it on the eye.
	}
	// The source was submitted on the very same graphics queue by the
	// desktop bridge. Ordering is sufficient; no CPU/GPU wait or readback.
	context.upload.retain(title->_image.Get());
	const auto depth = composition.activeDepth();
	list.OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto write = titleBarrier(target.image, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
	list.ResourceBarrier(1, &write);
	const auto src = wholeTitleImage(title->_image.Get());
	const auto dst = wholeTitleImage(target.image);
	list.CopyTextureRegion(&dst, (target.width - w) / 2, (target.height * 3 / 4) - h / 2, 0, &src, nullptr);
	const auto restore = titleBarrier(target.image, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
	list.ResourceBarrier(1, &restore);
	list.OMSetRenderTargets(1, &target.color, FALSE, depth.ptr ? &depth : nullptr);
}

void NativeOpenXRPreparedPacket::blendDesktopMissionTimeHud(const OpenXREyeSceneDraw::Context& context,
	CompositionTarget& composition) const
{
	const auto& overlay = _desktopHud;
	if (!overlay || !overlay->_desktopTicket || overlay->_desktopTicket->state != FrameUpload::SubmissionState::Submitted ||
		!overlay->_coverage || !overlay->_coverage->available(context.upload)) {
		return;
	}
	auto& state = *_renderer._state;
	const auto& pass = context.pass;
	const auto out = composition.writable(&pass.commands);
	if (!out.width || !out.height || !overlay->_width || !overlay->_height ||
		out.image == overlay->_coverage->resource()) {
		return;
	}
	// Screen-locked diagnostic overlay. Fit the original desktop aspect
	// ratio rather than stretching its glyphs to the eye target shape.
	const float sourceAspect = static_cast<float>(overlay->_width) / overlay->_height;
	const float eyeAspect = static_cast<float>(out.width) / out.height;
	const float x = std::min(1.0f, sourceAspect / eyeAspect);
	const float y = std::min(1.0f, eyeAspect / sourceAspect);
	struct Vertex { float x, y, u, v; };
	const Vertex vertices[] = {{-x, y, 0, 0}, {x, y, 1, 0}, {-x, -y, 0, 1}, {x, -y, 1, 1}};
	state.uniformStaging.replace(state.hudQuad, sizeof(vertices), vertices);
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION2, sizeof(Vertex), 0);
	layout.add_vertex_component(vertex_format_data::TEX_COORD2, sizeof(Vertex), offsetof(Vertex, u));
	material mat;
	// TextureUpload is supplied directly (no bitmap-manager lookup).
	// A nonnegative map value selects the stock shader's textured path.
	mat.set_texture_map(TM_BASE_TYPE, 0);
	mat.set_texture_type(material::TEX_TYPE_INTERFACE);
	mat.set_texture_addressing(TMAP_ADDRESS_CLAMP);
	mat.set_blend_mode(ALPHA_BLEND_PREMULTIPLIED);
	mat.set_depth_mode(ZBUFFER_TYPE_NONE);
	mat.set_cull_mode(false);
	mat.set_color(255, 255, 255, 255);
	matrix4 identity;
	vm_matrix4_set_identity(&identity);
	const Matrices matrices(identity, identity);
	const auto depth = composition.activeDepth();
	state.primitive.draw(&pass.commands, state.uniformStaging, context.upload, context.descriptors,
		{out.color, depth, CompositionTarget::Format, depth.ptr ? CompositionTarget::DepthFormat : DXGI_FORMAT_UNKNOWN,
			pass.viewport, pass.scissor, false, true, DefaultMaterialPass::ClipDepth::ZeroToOne, state.primitiveWinding},
		{mat, layout, PRIM_TYPE_TRISTRIP, gr_buffer_handle(state.hudQuad), 0, 0, 4, *overlay->_coverage, 0, 0.0f});
}

bool NativeOpenXRPreparedPacket::recordPrimitive(const Primitive& primitive, const matrix4& view,
	const matrix4& projection) const
{
	auto& state = *_renderer._state;
	if (!state.context || primitive.first < 0 || primitive.count <= 0 ||
		primitive.state.get_clip_plane().enabled || primitive.state.get_shader_type() != SDR_TYPE_DEFAULT_MATERIAL ||
		primitive.state.get_layer_filter() != 0 || !finiteValues(view) || !finiteValues(projection)) {
		return false;
	}
	const auto& context = *state.context;
	const auto& pass = context.pass;
	D3D12_CPU_DESCRIPTOR_HANDLE depth{};
	DXGI_FORMAT colorFormat;
	if (state.composition) {
		colorFormat = CompositionTarget::Format;
	} else {
		colorFormat = SceneTargets::colorFormat(SceneTargets::Color::Scene);
		depth = context.scene.sceneGeometryViews(state.recording.commands).depth;
	}
	const auto& texture = state.bitmaps.resolve(primitive.state.get_texture_map(TM_BASE_TYPE),
		primitive.state.get_texture_type() == TCACHE_TYPE_AABITMAP, state.recording, context.upload);
	const Matrices matrices(view, projection);
	state.primitive.draw(state.recording.commands, state.buffers, context.upload, context.descriptors,
		{state.recording.rtv, depth, colorFormat, depth.ptr ? SceneTargets::DepthFormat : DXGI_FORMAT_UNKNOWN,
			pass.viewport, pass.scissor, state.linear, state.composition != nullptr,
			DefaultMaterialPass::ClipDepth::ZeroToOne, state.primitiveWinding},
		{primitive.state, primitive.layout, primitive.topology, primitive.buffer, primitive.byteOffset, primitive.first,
			primitive.count, texture, 0, 0.0f});
	return true;
}

} // namespace graphics::directx12
