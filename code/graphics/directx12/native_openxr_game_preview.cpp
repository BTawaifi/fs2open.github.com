#include "native_openxr_game_preview.h"

#include "bmpman/bmpman.h"
#include "bmpman/bm_internal.h"
#include "cmdline/cmdline.h"
#include "lighting/lighting.h"
#include "io/timer.h"
#include "model/modelrender.h"
#include "native_openxr_model_capture.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern SCP_vector<light> Lights; // The stock world light set copied by model_draw_list::init.

namespace graphics::directx12 {
namespace {

#define MODEL_SDR_FLAG_MODE_CPP
#include "def_files/data/effects/model_shader_flags.h"
#undef MODEL_SDR_FLAG_MODE_CPP
#undef SDR_FLAG

constexpr std::size_t MaxMissionPropDraws = 256;
struct MissionPropAdmission {
	std::array<std::uint8_t, MaxMissionPropDraws> owner{};
	bool anyLit = false;
};
std::optional<MissionPropAdmission> admitPropRanges(const NativeOpenXRGamePreview::MissionPropRanges& ranges,
	std::size_t propCount, std::size_t draws) noexcept
{
	if (!propCount || propCount > ranges.size() || !draws || draws > MaxMissionPropDraws) {
		return std::nullopt;
	}
	MissionPropAdmission result;
	std::size_t next = 0;
	for (std::size_t i = 0; i < propCount; ++i) {
		const auto& range = ranges[i];
		if (range.first != next || !range.count || range.count > draws - next) {
			return std::nullopt; // Missing, overlapping or unclaimed stock world draws.
		}
		std::fill_n(result.owner.begin() + next, range.count, static_cast<std::uint8_t>(i));
		next += range.count;
		result.anyLit |= range.lit;
	}
	return next == draws ? std::optional<MissionPropAdmission>(result) : std::nullopt;
}

bool admissibleMissionSuns() noexcept
{
	return !Cmdline_env && Lights.size() <= graphics::MAX_UNIFORM_LIGHTS &&
		std::all_of(Lights.begin(), Lights.end(), [](const light& entry) {
			const auto normSquared = vm_vec_dot(&entry.vec, &entry.vec);
			return entry.type == Light_Type::Directional && std::isfinite(normSquared) && normSquared > 1.0e-12f &&
				std::isfinite(entry.r * entry.intensity) && std::isfinite(entry.g * entry.intensity) &&
				std::isfinite(entry.b * entry.intensity);
		});
}

void requireXr(XrResult result, const char* op)
{
	if (result != XR_SUCCESS) {
		throw std::runtime_error(std::string(op) + ": XrResult " + std::to_string(static_cast<int>(result)));
	}
}

struct PreviewInstance {
	XrInstance handle = XR_NULL_HANDLE;
	~PreviewInstance() { if (handle != XR_NULL_HANDLE) { xrDestroyInstance(handle); } }

	void start()
	{
		XrInstanceCreateInfo create{};
		create.type = XR_TYPE_INSTANCE_CREATE_INFO;
		std::snprintf(create.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "FreeSpace Open DX12 preview");
		create.applicationInfo.applicationVersion = 1;
		create.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
		const char* extensions[]{NativeOpenXRRequirements::ExtensionName};
		create.enabledExtensionCount = 1;
		create.enabledExtensionNames = extensions;
		requireXr(xrCreateInstance(&create, &handle),
			"Initialize private OpenXR preview (requires active runtime and XR_KHR_D3D12_enable)");
	}

	XrSystemId headset() const
	{
		XrSystemGetInfo get{};
		get.type = XR_TYPE_SYSTEM_GET_INFO;
		get.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
		XrSystemId system = XR_NULL_SYSTEM_ID;
		requireXr(xrGetSystem(handle, &get, &system), "Find active OpenXR headset for private DX12 preview");
		if (system == XR_NULL_SYSTEM_ID) {
			throw std::runtime_error("OpenXR runtime did not provide a headset system");
		}
		return system;
	}
};

bool finite(const vec3d& v) noexcept
{
	return std::isfinite(v.xyz.x) && std::isfinite(v.xyz.y) && std::isfinite(v.xyz.z);
}

constexpr std::size_t MaxMissionBatchRows = 128;
constexpr int MaxMissionLods = 4;

bool admissibleMissionBatchTree(const polymodel& model, const polymodel_instance& instance,
	int id, int parent, unsigned depth, std::array<bool, MaxMissionBatchRows>& visited) noexcept
{
	if (id < 0 || id >= model.n_models || depth > 32 || visited[id]) {
		return false;
	}
	visited[id] = true;
	const auto& node = model.submodel[id];
	const auto& pose = instance.submodel[id];
	using Flag = Model::Submodel_flags;
	if (node.parent != parent || pose.blown_off || node.flags[Flag::Is_thruster] || node.flags[Flag::Is_damaged] ||
		node.flags[Flag::Is_live_debris] || node.flags[Flag::Can_move] ||
		node.rotation_type != MOVEMENT_TYPE_NONE || node.translation_type != MOVEMENT_TYPE_NONE ||
		node.look_at_submodel >= 0 || node.use_render_box || node.use_render_sphere || !pose.electrical_arcs.empty() ||
		!finite(node.offset) || pose.canonical_offset.xyz.x != 0.0f || pose.canonical_offset.xyz.y != 0.0f ||
		pose.canonical_offset.xyz.z != 0.0f || pose.canonical_prev_offset.xyz.x != 0.0f ||
		pose.canonical_prev_offset.xyz.y != 0.0f || pose.canonical_prev_offset.xyz.z != 0.0f ||
		!std::equal(std::begin(pose.canonical_orient.a1d), std::end(pose.canonical_orient.a1d),
			std::begin(vmd_identity_matrix.a1d)) ||
		!std::equal(std::begin(pose.canonical_prev_orient.a1d), std::end(pose.canonical_prev_orient.a1d),
			std::begin(vmd_identity_matrix.a1d)) ||
		std::any_of(node.trans_buffer.tex_buf.begin(), node.trans_buffer.tex_buf.end(),
			[](const buffer_data& group) { return group.n_verts > 0; })) {
		return false;
	}
	int child = node.first_child;
	while (child != -1) {
		if (!admissibleMissionBatchTree(model, instance, child, id, depth + 1, visited)) {
			return false;
		}
		child = model.submodel[child].next_sibling;
	}
	return true;
}

bool admissibleMissionBatchedModel(const polymodel& model, const polymodel_instance& instance, bool lit) noexcept
{
	if (model.n_models < 1 || static_cast<std::size_t>(model.n_models) > MaxMissionBatchRows ||
		model.n_detail_levels < 1 || model.n_detail_levels > MaxMissionLods || !model.submodel ||
		!instance.submodel || !(model.flags & PM_FLAG_BATCHED) || model.n_thrusters || model.num_debris_objects) {
		return false;
	}
	std::array<bool, MaxMissionBatchRows> visited{};
	for (int lod = 0; lod < model.n_detail_levels; ++lod) {
		const auto& batch = model.detail_buffers[lod];
		if (!(batch.flags & VB_FLAG_MODEL_ID) || (lit && !(batch.flags & VB_FLAG_NORMAL)) ||
			!std::isfinite(model.detail_depth[lod]) || batch.tex_buf.empty() ||
			!admissibleMissionBatchTree(model, instance, model.detail[lod], -1, 0, visited)) {
			return false;
		}
	}
	return std::all_of(visited.begin(), visited.begin() + model.n_models, [](bool used) { return used; });
}

bool matchesSelectedMissionLod(const polymodel& stock, const vertex_buffer* draw,
	const vertex_buffer*& selected) noexcept
{
	if (selected) {
		return selected == draw;
	}
	for (int i = 0; i < stock.n_detail_levels; ++i) {
		if (draw == &stock.detail_buffers[i]) {
			selected = draw;
			return true;
		}
	}
	return false;
}

std::shared_ptr<const std::vector<matrix4>> copyMissionBatch(const SCP_vector<matrix4>& table,
	std::size_t first, std::size_t count, std::size_t sourceSubmodels)
{
	if (!count || count != sourceSubmodels || count > MaxMissionBatchRows ||
		first > table.size() || count > table.size() - first) {
		return nullptr;
	}
	const auto begin = table.begin() + first, end = begin + count;
	if (!std::all_of(begin, end, [](const matrix4& row) {
		// Stock uses W=0 for visible and W=1 for hidden. Preserve the
		// authored FX or LOD mask rather than inventing an eye-side LOD.
		return (row.vec.pos.xyzw.w == 0.0f || row.vec.pos.xyzw.w == 1.0f) &&
			std::all_of(std::begin(row.a1d), std::end(row.a1d), [](float v) { return std::isfinite(v); });
	}) || std::none_of(begin, end, [](const matrix4& row) { return row.vec.pos.xyzw.w == 0.0f; })) {
		return nullptr;
	}
	return std::make_shared<const std::vector<matrix4>>(begin, end);
}

struct StaticPart {
	const vertex_buffer* mesh;
	vec3d offset; // Unscaled MODEL space, relative to detail root.
	vec3d min, max;
};

bool collectStaticParts(const polymodel& model, const polymodel_instance& instance, int index, int parent,
	const vec3d& parentOffset, unsigned depth, std::vector<bool>& seen, std::vector<StaticPart>& parts)
{
	// Guard malformed/deep native hierarchies before indexing or recursing.
	if (depth > 64 || index < 0 || index >= model.n_models || seen[index]) {
		return false;
	}
	seen[index] = true;
	const auto& node = model.submodel[index];
	const auto& pose = instance.submodel[index];
	if (node.parent != parent) {
		return false;
	}
	using Flag = Model::Submodel_flags;
	// Stock closeup does not show thruster subtrees and the stock renderer
	// skips blown-off instance branches. Do not evaluate their meshes/poses.
	if (pose.blown_off || node.flags[Flag::Is_thruster]) {
		return parent >= 0;
	}
	// A visible damaged/debris/alternate-LOD node, moving node, authored
	// render box/sphere or separate translucent pass is not this profile.
	// Reject the packet rather than silently hiding visible geometry.
	if (node.flags[Flag::Is_damaged] || node.flags[Flag::Is_live_debris] || node.flags[Flag::Is_lod] ||
		node.flags[Flag::Can_move] || node.rotation_type != MOVEMENT_TYPE_NONE ||
		node.translation_type != MOVEMENT_TYPE_NONE || node.look_at_submodel >= 0 ||
		node.use_render_box || node.use_render_sphere || !pose.electrical_arcs.empty() ||
		!finite(node.offset) || !finite(pose.canonical_offset) ||
		!std::all_of(std::begin(pose.canonical_offset.a1d), std::end(pose.canonical_offset.a1d),
			[](float value) { return value == 0.0f; }) ||
		!std::equal(std::begin(pose.canonical_orient.a1d), std::end(pose.canonical_orient.a1d),
			std::begin(vmd_identity_matrix.a1d)) ||
		(node.trans_buffer.flags & VB_FLAG_TRANS &&
			std::any_of(node.trans_buffer.tex_buf.begin(), node.trans_buffer.tex_buf.end(),
				[](const buffer_data& group) { return group.n_verts > 0; }))) {
		return false;
	}

	// The stock immediate path draws the detail root directly and pushes
	// each child with its parent-relative offset and canonical instance pose.
	// frame_of_reference is an animation reference, not a bind rotation.
	const auto offset = parent < 0 ? vmd_zero_vector : parentOffset + node.offset;
	if (!finite(offset)) {
		return false;
	}
	if (std::any_of(node.buffer.tex_buf.begin(), node.buffer.tex_buf.end(),
			[](const buffer_data& group) { return group.n_verts > 0; })) {
		const auto min = node.min + offset;
		const auto max = node.max + offset;
		if (!finite(min) || !finite(max) || min.xyz.x > max.xyz.x || min.xyz.y > max.xyz.y || min.xyz.z > max.xyz.z) {
			return false;
		}
		parts.push_back({&node.buffer, offset, min, max});
	}

	int childCount = 0;
	int child = node.first_child;
	while (child != -1) {
		if (++childCount > node.num_children ||
			!collectStaticParts(model, instance, child, index, offset, depth + 1, seen, parts)) {
			return false;
		}
		child = model.submodel[child].next_sibling;
	}
	return childCount == node.num_children;
}

std::optional<int> selectStockBaseFrame(const texture_info& texture, std::optional<int> elapsedMs)
{
	const int base = texture.GetTexture();
	if (base < 0 || !bm_is_valid(base)) {
		return std::nullopt;
	}
	const int frames = texture.GetNumFrames();
	if (frames <= 1) {
		return base; // Preserve the stock static path, even without a clock.
	}
	// The stock selector uses integer modulo/multiply and contiguous frame
	// handles. Refuse malformed timing or unverified BitmapManager groups
	// rather than substituting frame zero or guessing array membership.
	constexpr int MaxPreviewFrames = 256;
	const float periodMs = texture.GetTotalTime() * MILLISECONDS_PER_SECOND;
	if (!elapsedMs || *elapsedMs < 0 || frames > MaxPreviewFrames || !std::isfinite(periodMs) ||
		periodMs < 1.0f || static_cast<double>(periodMs) * frames > std::numeric_limits<int>::max() ||
		base > std::numeric_limits<int>::max() - (frames - 1)) {
		return std::nullopt;
	}
	int registeredFrames = 0;
	if (bm_get_info(base, nullptr, nullptr, nullptr, &registeredFrames) != base || registeredFrames != frames) {
		return std::nullopt;
	}
	const int selected = model_interp_get_texture(&texture, *elapsedMs);
	if (selected < base || selected - base >= frames || !bm_is_valid(selected) ||
		bm_get_info(selected, nullptr, nullptr, nullptr, &registeredFrames) != base || registeredFrames != frames) {
		return std::nullopt;
	}
	return selected;
}

std::unique_ptr<NativeOpenXRPreparedPacket> prepareHull(NativeOpenXRPreparedRenderer& prepared,
	const polymodel& model, const polymodel_instance& instance, const matrix& rotation, bool hasReplacementTextures,
	std::shared_ptr<const NativeOpenXRTitlePanel> title, std::optional<int> elapsedMs)
{
	if (hasReplacementTextures || model.id < 0 || instance.model_num != model.id || !instance.submodel ||
		(instance.texture_replace && std::any_of(instance.texture_replace->begin(), instance.texture_replace->end(),
			[](int handle) { return handle != -1; })) ||
		model.n_detail_levels <= 0 || model.n_models <= 0 || model.n_models > 4096 || !model.submodel ||
		model.n_textures < 0 || model.n_textures > MAX_MODEL_TEXTURES || !std::isfinite(model.rad) || model.rad < 0.0001f ||
		!model.vert_source.Vbuffer_handle.isValid() || !model.vert_source.Ibuffer_handle.isValid()) {
		return nullptr;
	}
	std::vector<bool> seen(static_cast<std::size_t>(model.n_models));
	std::vector<StaticPart> parts;
	if (!collectStaticParts(model, instance, model.detail[0], -1, vmd_zero_vector, 0, seen, parts) || parts.empty()) {
		return nullptr;
	}

	// Fit both the hull and its accepted rigid children on one preview
	// pedestal. Both eyes receive exactly the same model-space hierarchy.
	auto min = parts.front().min;
	auto max = parts.front().max;
	for (const auto& part : parts) {
		for (unsigned i = 0; i < 3; ++i) {
			min.a1d[i] = std::min(min.a1d[i], part.min.a1d[i]);
			max.a1d[i] = std::max(max.a1d[i], part.max.a1d[i]);
		}
	}
	const auto diagonal = max - min;
	const auto radius = std::max(model.rad, vm_vec_mag(&diagonal) * 0.5f);
	if (!std::isfinite(radius)) {
		return nullptr;
	}
	const float scale = 0.55f / radius;
	vec3d center;
	vm_vec_avg(&center, &min, &max);
	const vec3d pedestal{{{0.0f, 0.0f, 2.0f}}};
	const vec3d modelScale{{{scale, scale, scale}}};
	model_draw_list queue;
	queue.set_scale(&modelScale);

	for (const auto& part : parts) {
		auto local = part.offset - center;
		vm_vec_scale(&local, scale);
		vec3d offset;
		vm_vec_unrotate(&offset, &local, &rotation);
		const auto position = pedestal + offset;
		if (!finite(position)) {
			return nullptr;
		}
		queue.push_transform(&position, &rotation);
		const auto& mesh = *part.mesh;
		for (std::size_t i = 0; i < mesh.tex_buf.size(); ++i) {
			const auto& group = mesh.tex_buf[i];
			if (!group.n_verts) {
				continue;
			}
			if (!(mesh.flags & VB_FLAG_UV1) || group.texture < 0 || group.texture >= model.n_textures) {
				return nullptr;
			}
			const auto& surface = model.maps[group.texture];
			const auto& texture = surface.textures[TM_BASE_TYPE];
			if (surface.is_transparent) {
				return nullptr;
			}
			const auto bitmap = selectStockBaseFrame(texture, elapsedMs);
			if (!bitmap) {
				return nullptr;
			}
			// Store the selected immutable handle, not an animation or clock;
			// both eye draws consume it and pin the resolved GPU texture.
			model_material material;
			material.set_texture_map(TM_BASE_TYPE, *bitmap);
			// Keep the stock opaque material's alpha-bearing texture class;
			// an authored blended surface was rejected above.
			if (bm_has_alpha_channel(*bitmap)) {
				material.set_texture_type(material::TEX_TYPE_XPARENT);
			}
			material.set_lighting(false);
			material.set_depth_mode(ZBUFFER_TYPE_FULL);
			material.set_blend_mode(ALPHA_BLEND_NONE);
			material.set_cull_mode(false);
			material.set_color(1.0f, 1.0f, 1.0f, 1.0f);
			queue.addExplicitPreviewDraw(material, model.vert_source, mesh, i);
		}
		queue.pop_transform();
	}
	queue.init_render();

	OpenXRStaticPreviewView view{};
	view.basePosition = vmd_zero_vector;
	view.baseOrientation = vmd_identity_matrix;
	view.desktopTitle = std::move(title);
	return captureNativeOpenXRStaticPreview(prepared, queue, std::move(view));
}

} // namespace

struct NativeOpenXRGamePreview::State {
	explicit State(EngineFrameBridge& bridge)
	{
		instance.start();
		system = instance.headset();
		const auto requirements = NativeOpenXRRequirements::query(instance.handle, system, xrGetInstanceProcAddr);
		binding = NativeOpenXRPreparedRenderer::bindIdleGameBridge(bridge, requirements);
		prepared = std::make_unique<NativeOpenXRPreparedRenderer>(bridge, *binding);
		stock = std::make_unique<NativeOpenXRStockDraw>(*binding);
	}

	void poll()
	{
		for (unsigned n = 0; n < 64; ++n) {
			XrEventDataBuffer event{};
			event.type = XR_TYPE_EVENT_DATA_BUFFER;
			const auto polled = xrPollEvent(instance.handle, &event);
			if (polled == XR_EVENT_UNAVAILABLE) {
				return;
			}
			requireXr(polled, "Poll private DX12 OpenXR instance");
			if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
				throw std::runtime_error("The OpenXR preview runtime lost its instance");
			}
			if (session && event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
				requireXr(session->handleState(reinterpret_cast<const XrEventDataSessionStateChanged&>(event)),
					"Update private DX12 OpenXR session");
			}
		}
	}

	bool renderPacket(const NativeOpenXRPreparedPacket& packet, NativeOpenXRSceneActor::Options options)
	{
		if (!session) {
			actor = std::make_unique<NativeOpenXRSceneActor>(*binding, *stock, options);
			recorder = std::make_unique<NativeOpenXREyeRenderer>(*binding, *actor);
			session = std::make_unique<NativeOpenXRSession>(instance.handle, system, *binding, *recorder,
				std::initializer_list<DXGI_FORMAT>{NativeOpenXRSceneActor::RgbaFormat, NativeOpenXRSceneActor::BgraFormat});
			poll();
		}
		if (session->terminal()) {
			throw std::runtime_error("The OpenXR preview session ended");
		}
		if (!session->running()) {
			return false;
		}
		// This bounds image wait only, not xrWaitFrame/runtime pacing.
		if (!actor->setGamma(options.gamma)) {
			throw std::runtime_error("The OpenXR preview could not adopt the current gamma");
		}
		const auto result = packet.renderFrame(*stock, *session, 4'000'000);
		if (recorder->graphicsFailed()) {
			check(recorder->lastError(), "Submit private DX12 OpenXR preview");
		}
		if (actor->lastError()) {
			std::rethrow_exception(actor->lastError());
		}
		if (XR_FAILED(result.status) || result.status == XR_SESSION_LOSS_PENDING) {
			requireXr(result.status, "Render private DX12 OpenXR preview");
		}
		return result.submittedLayer;
	}

	void logOnce(const char* detail) noexcept
	{
		if (!logged) {
			std::fprintf(stderr, "Private DX12 OpenXR preview: %s\n", detail);
			logged = true;
		}
	}

	PreviewInstance instance;
	XrSystemId system = XR_NULL_SYSTEM_ID;
	std::unique_ptr<NativeOpenXRBinding> binding;
	std::unique_ptr<NativeOpenXRPreparedRenderer> prepared;
	std::unique_ptr<NativeOpenXRStockDraw> stock;
	std::unique_ptr<NativeOpenXRSceneActor> actor;
	std::unique_ptr<NativeOpenXREyeRenderer> recorder;
	std::unique_ptr<NativeOpenXRSession> session;
	std::shared_ptr<const NativeOpenXRTitlePanel> title;
	std::string titleText;
	int titleModel = -1, titleInstance = -1;
	const void* titleFont = nullptr;
	bool titleRecordedThisFrame = false;
	struct TextureClock { int model, instance, elapsedMs; };
	std::optional<TextureClock> textureClock;
	struct MissionCamera { vec3d position; matrix orientation; float zNear, zFar; };
	struct MissionGeometry {
		indexed_vertex_source source;
		vertex_buffer mesh;
		std::uint64_t vertexRevision = 0, indexRevision = 0;
		int bitmap = -1;
		uint bitmapSignature = 0;
	};
	struct MissionPacket {
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		std::vector<std::unique_ptr<MissionGeometry>> geometry;
		std::unique_ptr<NativeOpenXRPreparedPacket> packet;
		bool hudAttempted = false;
	};
	std::optional<MissionCamera> missionCamera;
	std::optional<MissionPacket> missionPacket;
	std::optional<std::pair<float, float>> missionClip;
	bool missionCaptureArmed = false, missionLogged = false, missionSubmissionLogged = false;
	bool failed = false, logged = false, unsupportedLogged = false;
};

NativeOpenXRGamePreview::NativeOpenXRGamePreview(EngineFrameBridge& bridge)
	: _state(std::make_unique<State>(bridge)) {}

NativeOpenXRGamePreview::~NativeOpenXRGamePreview()
{
	endBriefing();
}

void NativeOpenXRGamePreview::noteBriefingTextureClock(int model, int instance, int elapsedMs) noexcept
{
	auto& state = *_state;
	state.textureClock.reset();
	if (!state.failed && model >= 0 && instance >= 0 && elapsedMs >= 0) {
		state.textureClock = State::TextureClock{model, instance, elapsedMs};
	}
}

void NativeOpenXRGamePreview::captureBriefingTitle(int model, int instance, std::string_view text,
	const void* fontIdentity, unsigned logicalBandHeight) noexcept
{
	auto& state = *_state;
	state.titleRecordedThisFrame = false;
	if (state.failed || model < 0 || instance < 0 || text.empty() || text.size() > 256 || !fontIdentity || !logicalBandHeight) {
		return;
	}
	try {
		const bool sameTitle = model == state.titleModel && instance == state.titleInstance && text == state.titleText &&
			fontIdentity == state.titleFont;
		state.title = state.prepared->captureDesktopTitle(logicalBandHeight, sameTitle ? state.title : nullptr);
		if (state.title) {
			if (!sameTitle) {
				state.titleText = text;
				state.titleModel = model;
				state.titleInstance = instance;
				state.titleFont = fontIdentity;
			}
			state.titleRecordedThisFrame = true;
		}
	} catch (...) {
		// The title is optional. Do not let a bad crop/allocation disturb
		// desktop drawing or publish an old plate for a new selection.
		state.title.reset();
	}
}

void NativeOpenXRGamePreview::renderBriefingHull(const polymodel* model, const polymodel_instance* instance,
	const matrix& orientation, bool hasReplacementTextures, std::string_view titleText) noexcept
{
	auto& state = *_state;
	const bool hasTitleThisFrame = std::exchange(state.titleRecordedThisFrame, false);
	const auto textureClock = std::exchange(state.textureClock, std::nullopt);
	if (!model || !instance) {
		endBriefing();
		return;
	}
	if (state.failed || !state.prepared->gameBridgeIdle()) {
		return; // Never create an implicit desktop phase or XR draw.
	}
	try {
		if (state.session) {
			state.poll();
			if (state.session->terminal()) {
				throw std::runtime_error("The OpenXR preview session ended");
			}
			if (!state.session->running()) {
				return;
			}
		}

		// Borrow geometry while this synchronous briefing call runs. No
		// detached stock model/bitmap refs cross an OnFrame or another flip.
		const bool matchesTitle = hasTitleThisFrame && state.titleModel == model->id &&
			state.titleInstance == instance->id && titleText == state.titleText;
		const auto elapsedMs = textureClock && textureClock->model == model->id && textureClock->instance == instance->id
			? std::optional<int>(textureClock->elapsedMs) : std::nullopt;
		const auto packet = prepareHull(*state.prepared, *model, *instance, orientation, hasReplacementTextures,
			matchesTitle ? state.title : nullptr, elapsedMs);
		if (!packet) {
			if (!state.unsupportedLogged) {
				std::fputs("Private DX12 OpenXR preview: this static primary-LOD hull or one of its visible child branches is unsupported\n", stderr);
				state.unsupportedLogged = true;
			}
			endBriefing();
			return; // No authored packet: do not call blocking xrWaitFrame.
		}
		state.unsupportedLogged = false;
		state.renderPacket(*packet, {});
	} catch (const std::exception& error) {
		state.logOnce(error.what());
		state.failed = true;
		endBriefing();
	} catch (...) {
		state.logOnce("Unknown failure");
		state.failed = true;
		endBriefing();
	}
}

void NativeOpenXRGamePreview::beginMissionFrame(const vec3d& position, const matrix& orientation,
	float zNear, float zFar) noexcept
{
	auto& state = *_state;
	state.missionPacket.reset();
	state.missionCamera.reset();
	state.missionCaptureArmed = false;
	if (!state.failed && std::isfinite(zNear) && std::isfinite(zFar) && zNear > 0.0f && zNear < zFar &&
		std::all_of(std::begin(position.a1d), std::end(position.a1d), [](float value) { return std::isfinite(value); }) &&
		std::all_of(std::begin(orientation.a1d), std::end(orientation.a1d), [](float value) { return std::isfinite(value); })) {
		state.missionCamera = State::MissionCamera{position, orientation, zNear, zFar};
		state.missionCaptureArmed = true;
	}
}

void NativeOpenXRGamePreview::sealMissionCapture() noexcept
{
	_state->missionCaptureArmed = false;
}

bool NativeOpenXRGamePreview::canCaptureMissionFrame() const noexcept
{
	const auto& state = *_state;
	return !state.failed && state.missionCaptureArmed && state.missionCamera && !state.missionPacket &&
		state.prepared->missionCaptureAvailable() &&
		(!state.missionClip || *state.missionClip == std::make_pair(state.missionCamera->zNear, state.missionCamera->zFar));
}

bool NativeOpenXRGamePreview::admitMissionProp(const polymodel& model, const polymodel_instance& instance, bool lit) const noexcept
{
	if (!canCaptureMissionFrame() || (lit && !admissibleMissionSuns()) || model.n_textures <= 0 || model.n_textures > MAX_MODEL_TEXTURES ||
		model.n_models < 1 || model.n_detail_levels < 1 || !model.submodel || model.n_glow_point_banks || model.num_ins ||
		!model.vert_source.Vbuffer_handle.isValid() || !model.vert_source.Ibuffer_handle.isValid() ||
		!_state->prepared->missionBufferRevision(model.vert_source.Vbuffer_handle.value()) ||
		!_state->prepared->missionBufferRevision(model.vert_source.Ibuffer_handle.value()) || model.id < 0 || model.id != instance.model_num || !instance.submodel ||
		(instance.texture_replace && std::any_of(instance.texture_replace->begin(), instance.texture_replace->end(),
			[](int handle) { return handle != -1; }))) {
		return false;
	}
	if (model.n_models == 1 && model.n_detail_levels == 1) {
		// The existing single-mesh preview still matches its proved path.
		if (model.detail[0] != 0 || model.submodel[0].first_child != -1 ||
			(lit && !(model.submodel[0].buffer.flags & VB_FLAG_NORMAL))) {
			return false;
		}
	} else if (!admissibleMissionBatchedModel(model, instance, lit)) {
		return false;
	}
	for (int i = 0; i < model.n_textures; ++i) {
		const auto& map = model.maps[i];
		const int base = map.textures[TM_BASE_TYPE].GetTexture();
		if (map.is_transparent || map.textures[TM_BASE_TYPE].GetNumFrames() != 1 ||
			base < 0 || !bm_is_valid(base) || bm_has_alpha_channel(base)) {
			return false;
		}
		for (int type = TM_BASE_TYPE + 1; type < TM_NUM_TYPES; ++type) {
			if (map.textures[type].GetTexture() >= 0) {
				return false;
			}
		}
	}
	return true;
}

void NativeOpenXRGamePreview::captureMissionWorld(model_draw_list& world,
	const MissionPropRanges& ranges, std::size_t propCount) noexcept
{
	auto& state = *_state;
	const std::size_t draws = world.privatePreparedDrawCount();
	const auto admission = admitPropRanges(ranges, propCount, draws);
	if (!canCaptureMissionFrame() || !admission || (admission->anyLit && !admissibleMissionSuns())) {
		return;
	}
	try {
		const auto recording = state.prepared->captureMissionFrame();
		if (!recording || !recording->ticket) {
			return;
		}
		const auto& camera = *state.missionCamera;
		using DirectionalLighting = NativeOpenXRPreparedPacket::DirectionalLighting;
		std::array<DirectionalLighting::Source, graphics::MAX_UNIFORM_LIGHTS> suns{};
		const auto sunCount = admission->anyLit ? Lights.size() : 0;
		for (std::size_t i = 0; i < sunCount; ++i) {
			const auto& source = Lights[i];
			auto& sun = suns[i];
			sun.towardSun = source.vec;
			vm_vec_negate(&sun.towardSun);
			sun.rgb = {{{source.r * source.intensity, source.g * source.intensity, source.b * source.intensity}}};
		}
		State::MissionPacket pending;
		pending.ticket = recording->ticket;
		NativeOpenXRPreparedPacket::Data data{camera.position, camera.orientation, {}, {}, {}, {}, recording->tone};
		std::array<std::shared_ptr<const std::vector<matrix4>>, MaxMissionProps> batches{};
		std::array<const vertex_buffer*, MaxMissionProps> selectedLods{};
		const auto& rows = world.privatePreparedBatchRows();
		std::size_t nextBatch = 0;
		for (std::size_t i = 0; i < propCount; ++i) {
			const auto& range = ranges[i];
			if (range.batchFirst != nextBatch || range.batchCount > rows.size() - nextBatch) {
				return;
			}
			if (range.batchedModel) {
				batches[i] = copyMissionBatch(rows, range.batchFirst, range.batchCount, range.batchedModel->n_models);
				if (!batches[i]) {
					return;
				}
			} else if (range.batchCount != 0) {
				return;
			}
			nextBatch += range.batchCount;
		}
		if (nextBatch != rows.size()) {
			return;
		}
		std::array<bool, MaxMissionPropDraws> consumed{};
		if (!world.visitIndexedPreparedModelDraws([&](std::size_t inserted, const queued_buffer_draw& draw,
			const graphics::model_uniform_data& constants) {
			if (inserted >= draws || std::exchange(consumed[inserted], true)) {
				return false;
			}
			const auto owner = admission->owner[inserted];
			const auto& range = ranges[owner];
			const bool lit = range.lit;
			const bool batched = batches[owner] != nullptr;
			if (batched) {
				const auto& stock = *range.batchedModel;
				matrix4 identity;
				vm_matrix4_set_identity(&identity);
				if (draw.vert_src != &stock.vert_source || draw.transform_buffer_offset != range.batchFirst ||
					constants.buffer_matrix_offset != static_cast<int>(range.batchFirst) ||
					!std::equal(std::begin(identity.a1d), std::end(identity.a1d), std::begin(constants.modelMatrix.a1d)) ||
					!matchesSelectedMissionLod(stock, draw.buffer, selectedLods[owner])) {
					return false;
				}
			}
			const auto& material = draw.render_material;
			const auto flags = material.get_shader_runtime_flags() | material.get_shader_runtime_early_flags();
			const auto baseOnly = MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_HDR | MODEL_SDR_FLAG_DEFERRED |
				(lit ? MODEL_SDR_FLAG_LIGHT : 0) | (batched ? MODEL_SDR_FLAG_TRANSFORM : 0);
			const auto& mask = material.get_color_mask();
			const int bitmap = material.get_texture_map(TM_BASE_TYPE);
			if (!draw.vert_src || !draw.buffer || !draw.vert_src->Vbuffer_handle.isValid() ||
				!draw.vert_src->Ibuffer_handle.isValid() || draw.texi >= draw.buffer->tex_buf.size() ||
				(!batched && draw.transform_buffer_offset != INVALID_SIZE) || draw.prev_transform_stride ||
				constants.prev_transform_stride ||
				material.get_depth_mode() != ZBUFFER_TYPE_FULL || material.get_blend_mode() != ALPHA_BLEND_NONE ||
				material.get_shader_type() != SDR_TYPE_MODEL || (flags & ~baseOnly) || material.is_lit() != lit ||
				(lit && !(draw.buffer->flags & VB_FLAG_NORMAL)) ||
				material.is_batched() != batched || material.is_shadow_casting() || material.is_shadow_receiving() ||
				material.is_fogged() || material.get_hull_optics() || material.get_layer_filter() ||
				material.get_animated_effect() >= 0 || material.has_buffer_blend_modes() || material.is_stencil_enabled() ||
				!mask.x || !mask.y || !mask.z || !mask.w || material.is_hdr() != data.tone.has_value() ||
				constants.warp_active || constants.use_clip_plane || constants.effect_num >= 0 || constants.blend_alpha ||
				bitmap < 0 || !bm_is_valid(bitmap) || bm_has_alpha_channel(bitmap) ||
				!std::all_of(std::begin(constants.modelMatrix.a1d), std::end(constants.modelMatrix.a1d),
					[](float value) { return std::isfinite(value); })) {
				return false;
			}
			const auto vertexRevision = state.prepared->missionBufferRevision(draw.vert_src->Vbuffer_handle.value());
			const auto indexRevision = state.prepared->missionBufferRevision(draw.vert_src->Ibuffer_handle.value());
			const auto& part = draw.buffer->tex_buf[draw.texi];
			if (!vertexRevision || !indexRevision || !part.n_verts) {
				return false;
			}
			auto geometry = std::make_unique<State::MissionGeometry>();
			geometry->source = *draw.vert_src;
			geometry->source.Vertex_list.reset();
			geometry->source.Index_list.reset();
			geometry->vertexRevision = *vertexRevision;
			geometry->indexRevision = *indexRevision;
			geometry->bitmap = bitmap;
			geometry->bitmapSignature = bm_get_entry(bitmap)->signature;
			auto& mesh = geometry->mesh;
			mesh.flags = draw.buffer->flags;
			mesh.stride = draw.buffer->stride;
			mesh.vertex_offset = draw.buffer->vertex_offset;
			mesh.vertex_num_offset = draw.buffer->vertex_num_offset;
			mesh.layout = draw.buffer->layout;
			auto& group = mesh.tex_buf.emplace_back(); // No borrowed poly_list or CPU index storage.
			group.flags = part.flags;
			group.texture = part.texture;
			group.n_verts = part.n_verts;
			group.i_first = part.i_first;
			group.i_last = part.i_last;
			group.index_offset = part.index_offset;
			auto eyeMaterial = material;
			// Only the guarded diffuse-only opaque G-buffer case above maps
			// to a stock eye forward shader, not desktop deferred parity.
			// The eye targets are non-temporal and do not use velocity.
			eyeMaterial.set_deferred_lighting(false);
			eyeMaterial.set_velocity_output(false);
			auto& model = data.worldModels.emplace_back(NativeOpenXRPreparedPacket::Model{
				eyeMaterial, &geometry->source, &geometry->mesh, 0, {}});
			std::memcpy(&model.constants, &constants, sizeof(constants));
			if (batched) {
				model.batchRows = batches[owner];
				model.constants.buffer_matrix_offset = 0; // Bounded one-prop slice.
				model.constants.flags = eyeMaterial.get_shader_runtime_flags() | eyeMaterial.get_shader_runtime_early_flags();
			}
			if (lit) {
				model.directionalLighting = DirectionalLighting::capture(constants, suns.data(), sunCount);
				if (!model.directionalLighting) {
					return false;
				}
				model.constants.flags = eyeMaterial.get_shader_runtime_flags() | eyeMaterial.get_shader_runtime_early_flags();
			} else {
				model.constants.n_lights = 0;
			}
			pending.geometry.emplace_back(std::move(geometry));
			return true;
		}) || pending.geometry.size() != draws) {
			return;
		}
		pending.packet = std::make_unique<NativeOpenXRPreparedPacket>(*state.prepared, std::move(data));
		state.missionPacket.emplace(std::move(pending));
	} catch (...) {
		// Diagnostic admission must not interrupt the stock desktop frame.
		state.missionPacket.reset();
	}
}

bool NativeOpenXRGamePreview::beginMissionTimeHud() noexcept
{
	auto& state = *_state;
	if (state.failed || state.missionCaptureArmed || !state.missionPacket || state.missionPacket->hudAttempted) {
		return false;
	}
	state.missionPacket->hudAttempted = true;
	try {
		return state.prepared->beginDesktopMissionTimeHud(state.missionPacket->ticket);
	} catch (...) {
		return false; // Never skip or retry the original stock timer draw.
	}
}

void NativeOpenXRGamePreview::endMissionTimeHud() noexcept
{
	auto& state = *_state;
	auto hud = state.prepared->endDesktopMissionTimeHud();
	if (state.missionPacket) {
		state.missionPacket->packet->attachDesktopMissionTimeHud(std::move(hud));
	}
}

void NativeOpenXRGamePreview::renderMissionFrame() noexcept
{
	auto& state = *_state;
	const auto camera = std::exchange(state.missionCamera, {});
	auto pending = std::exchange(state.missionPacket, {});
	state.missionCaptureArmed = false;
	if (state.failed || !camera) {
		return;
	}
	if (!pending || pending->ticket->state != FrameUpload::SubmissionState::Submitted ||
		!state.prepared->gameBridgeIdle()) {
		if (!state.missionLogged && !pending) {
			std::fputs("Private DX12 OpenXR mission preview: no eligible complete opaque prop set in the stock world queue\n", stderr);
			state.missionLogged = true;
		}
		return;
	}
	for (const auto& item : pending->geometry) {
		if (state.prepared->missionBufferRevision(item->source.Vbuffer_handle.value()) != item->vertexRevision ||
			state.prepared->missionBufferRevision(item->source.Ibuffer_handle.value()) != item->indexRevision ||
			!bm_is_valid(item->bitmap) || bm_get_entry(item->bitmap)->signature != item->bitmapSignature) {
			return;
		}
	}
	const auto clip = std::make_pair(camera->zNear, camera->zFar);
	if (state.missionClip && state.missionClip != clip) {
		return;
	}
	state.missionClip = clip;
	try {
		NativeOpenXRSceneActor::Options options;
		options.nearPlane = clip.first;
		options.farPlane = clip.second;
		options.gamma = Gr_gamma;
		if (state.session) {
			state.poll();
		}
		if (state.renderPacket(*pending->packet, options) && !state.missionSubmissionLogged) {
			std::fputs("Private DX12 OpenXR mission preview: recorded both eyes and submitted the stock world prop projection\n", stderr);
			state.missionSubmissionLogged = true;
		}
	} catch (const std::exception& error) {
		state.logOnce(error.what());
		state.failed = true;
		endMission();
	} catch (...) {
		state.logOnce("Unknown mission preview failure");
		state.failed = true;
		endMission();
	}
}

void NativeOpenXRGamePreview::endMission() noexcept
{
	auto& state = *_state;
	state.missionCamera.reset();
	state.missionPacket.reset();
	state.missionClip.reset();
	state.missionCaptureArmed = false;
	state.missionLogged = state.missionSubmissionLogged = false;
	state.prepared->releaseDesktopMissionTimeHud();
	endBriefing();
}

void NativeOpenXRGamePreview::endBriefing() noexcept
{
	auto& state = *_state;
	state.title.reset();
	state.textureClock.reset();
	state.titleRecordedThisFrame = false;
	state.titleModel = state.titleInstance = -1;
	state.titleFont = nullptr;
	state.titleText.clear();
	if (!state.session) {
		state.recorder.reset();
		state.actor.reset();
		return;
	}
	// Give the runtime a bounded courtesy period to deliver STOPPING; the
	// session owner handles that event and retires eye GPU work on teardown.
	try {
		if (state.session->running() && xrRequestExitSession(state.session->session()) == XR_SUCCESS) {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
			while (state.session->running() && std::chrono::steady_clock::now() < deadline) {
				state.poll();
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
	} catch (const std::exception& error) {
		state.logOnce(error.what());
	} catch (...) {
		state.logOnce("Unknown OpenXR exit failure");
	}
	state.session.reset();
	state.recorder.reset();
	state.actor.reset();
}

} // namespace graphics::directx12
