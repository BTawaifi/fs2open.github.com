#pragma once

#include "engine_forward_models.h"
#include "frame_upload.h"
#include "geometry.h"
#include "graphics/material.h"
#include "temporal_motion.h"
#include "graphics/matrix.h"
#include "graphics/util/uniform_structs.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>

namespace graphics::directx12 {

// ModelData was packed from gr_get_velocity_uniforms while the draw's world
// or cockpit camera was active. Do not sample the global camera again at
// dispatch time, and do not replace actual previous geometry with current.
inline void requireStockModelMotion(const FrameUpload::Slice& constants, bool batched)
{
	using Data = graphics::model_uniform_data;
	static_assert(offsetof(Data, prevModelMatrix) == 1056 && offsetof(Data, velocity) == 1120 &&
		offsetof(Data, prev_transform_stride) == 1256 && sizeof(graphics::velocity_camera_data) == 136);
	graphics::velocity_camera_data camera;
	matrix4 previousModel;
	int previousStride;
	std::memcpy(&camera, constants.cpu + offsetof(Data, velocity), sizeof(camera));
	std::memcpy(&previousModel, constants.cpu + offsetof(Data, prevModelMatrix), sizeof(previousModel));
	std::memcpy(&previousStride, constants.cpu + offsetof(Data, prev_transform_stride), sizeof(previousStride));
	auto finite = [](const matrix4& matrix) {
		return std::all_of(std::begin(matrix.a1d), std::end(matrix.a1d),
			[](float v) { return std::isfinite(v); });
	};
	if (!Gr_motion_vectors_active || !finite(camera.viewProj) || !finite(camera.prevViewProj) ||
		!finite(previousModel) || !std::isfinite(camera.uvScale[0]) || !std::isfinite(camera.uvScale[1]) ||
		camera.uvScale[0] <= 0 || camera.uvScale[1] <= 0 ||
		(camera.viewProj.a1d[3] == 0 && camera.viewProj.a1d[7] == 0 &&
			camera.viewProj.a1d[11] == 0 && camera.viewProj.a1d[15] == 0) ||
		(batched && previousStride <= 0)) {
		throw std::logic_error("Native model motion requires the captured draw camera and genuine previous transforms");
	}
}

inline void stageAcceptedTemporalCamera(const FrameUpload::Slice& constants,
	const TemporalMatrix& capturedWorldClip, const TemporalMatrix* acceptedWorldClip)
{
	using Data = graphics::model_uniform_data;
	graphics::velocity_camera_data camera;
	std::memcpy(&camera, constants.cpu + offsetof(Data, velocity), sizeof(camera));
	if (!std::equal(capturedWorldClip.begin(), capturedWorldClip.end(), std::begin(camera.viewProj.a1d))) {
		throw std::logic_error("Private DX12 temporal draw camera differs from its captured world camera");
	}
	// The private temporal route only accepts an unscissored full-scene
	// viewport. A finite but smaller scale silently shrinks object flow.
	if (camera.uvScale[0] != 1.0f || camera.uvScale[1] != 1.0f) {
		throw std::logic_error("Private DX12 temporal draw requires full-scene authored motion UV scale");
	}
	// The stock prior may have advanced on an unsubmitted capture. Use
	// the exact accepted camera shared with the fullscreen gather. Only
	// XY/W is consumed for velocity, so the D3D Z range is immaterial here.
	// A zero prior is the stock w<=0 no-history case. Preserve both actual
	// model matrices and the previous submodel span supplied by the game.
	const TemporalMatrix noPrior{};
	const auto& previous = acceptedWorldClip ? *acceptedWorldClip : noPrior;
	std::copy(previous.begin(), previous.end(), std::begin(camera.prevViewProj.a1d));
	std::memcpy(constants.cpu + offsetof(Data, velocity), &camera, sizeof(camera));
}

// Forward and deferred opaque models stage exactly the same accepted pose
// into the draw-private ModelData. Returns the key for stock batched rows.
inline std::optional<TemporalObjectHistory::Key> stageAcceptedTemporalModel(const FrameUpload::Slice& constants,
	const EngineForwardModels::Frame::TemporalRaster& raster, BufferStore& buffers, const model_material& material,
	const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group, bool batched, bool diffuse)
{
	using ModelData = graphics::model_uniform_data;
	std::optional<TemporalObjectHistory::Key> batchKey;
	stageAcceptedTemporalCamera(constants, raster.capturedWorldClip,
		raster.acceptedWorldClip);
	const auto signature = material.get_temporal_object_signature();
	const auto model = material.get_temporal_model_num();
	if (signature <= 0 || model < 0) {
		throw std::logic_error("Private DX12 FSR needs a stable world object motion identity");
	}
	const auto vb = source.Vbuffer_handle.value();
	const auto ib = source.Ibuffer_handle.value();
	const auto vertexRevision = buffers.staticRevision(vb);
	const auto indexRevision = buffers.staticRevision(ib);
	if (!raster.objectHistory || !vertexRevision || !indexRevision) {
		throw std::logic_error("Private DX12 object motion needs immutable cross-frame geometry");
	}
	const auto& part = mesh.tex_buf[group];
	const vertex_format_data* position = nullptr;
	for (std::size_t i = 0; i < mesh.layout.get_num_vertex_components(); ++i) {
		const auto* element = mesh.layout.get_vertex_component(i);
		if (element->format_type == vertex_format_data::POSITION3 ||
			element->format_type == vertex_format_data::POSITION4) {
			position = element;
			break;
		}
	}
	if (!position || position->buffer_number || position->divisor) {
		throw std::logic_error("Private DX12 object motion requires an exact interleaved position layout");
	}
	const TemporalObjectHistory::Key key{
		static_cast<std::uint64_t>(signature), static_cast<std::uint64_t>(model),
		static_cast<std::uint64_t>(vb), *vertexRevision, static_cast<std::uint64_t>(ib), *indexRevision,
		source.Vertex_offset, source.Base_vertex_offset, source.Index_offset,
		mesh.vertex_offset, mesh.vertex_num_offset, mesh.stride, group,
		part.index_offset, static_cast<std::uint64_t>(part.n_verts), static_cast<std::uint64_t>(part.flags),
		static_cast<std::uint64_t>(position->format_type), position->offset, position->stride,
		static_cast<std::uint64_t>(material.get_texture_map(TM_BASE_TYPE)),
		static_cast<std::uint64_t>(material.get_texture_map(TM_GLOW_TYPE)),
		static_cast<std::uint64_t>(material.get_texture_map(TM_NORMAL_TYPE))};
	TemporalMatrix current{};
	std::memcpy(current.data(), constants.cpu + offsetof(ModelData, modelMatrix), sizeof(current));
	auto* const priorBytes = constants.cpu + offsetof(ModelData, prevModelMatrix);
	EngineForwardModels::TemporalPoseDiagnostic diagnostic;
	if (raster.poseObserver && !batched) {
		std::memcpy(diagnostic.sourcePrior.data(), priorBytes, sizeof(diagnostic.sourcePrior));
	}
	if (batched) {
		// Stock batched rows already contain each submodel's full
		// world transform; extra model-space transforms are ambiguous.
		const TemporalMatrix identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
		TemporalMatrix previous{};
		std::memcpy(previous.data(), priorBytes, sizeof(previous));
		if (current != identity || previous != identity) {
			throw std::logic_error("Private DX12 temporal batch requires the stock identity model matrices");
		}
		batchKey = key;
	} else {
		if (const auto* prior = raster.objectHistory->observe(key, current)) {
			std::memcpy(priorBytes, prior->data(), sizeof(*prior));
			diagnostic.usedAcceptedPose = true;
		}
	}
	// On a miss the gather resets this exact frame; leave the
	// stock pose bytes intact, not a fabricated current-as-prior.
	// The stock textured variant discards pixels with alpha < .95
	// for its opaque packed blend mode. Untextured colors have no
	// such discard, so require explicit authored coverage.
	int blend;
	float alpha;
	std::memcpy(&blend, constants.cpu + offsetof(ModelData, blend_alpha), sizeof(blend));
	std::memcpy(&alpha, constants.cpu + offsetof(ModelData, color) + 3 * sizeof(float), sizeof(alpha));
	if ((diffuse && blend != 0) ||
		(!diffuse && (!std::isfinite(alpha) || alpha < 0.5f))) {
		throw std::logic_error("Private DX12 temporal raster cannot guarantee velocity coverage for this material");
	}
	if (const auto observer = !batched ? raster.poseObserver : nullptr) {
		// Read back the actual bytes the draw will bind, not a second
		// predictor or the desired value. No GPU synchronization.
		std::memcpy(diagnostic.stagedPrior.data(), priorBytes, sizeof(diagnostic.stagedPrior));
		(*observer)(diagnostic);
	}
	return batchKey;
}

} // namespace graphics::directx12
