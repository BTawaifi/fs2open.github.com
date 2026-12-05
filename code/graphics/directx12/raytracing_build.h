#pragma once

#include "frame_upload.h"

namespace graphics::directx12 {

class ViewportRenderer;

// Isolated DXR building block. Own it on the render thread and destroy it
// before its viewport. Builds and query leases use that viewport's active
// direct recording and fence-retained upload slots.
// Requires DXR 1.1 and Shader Model 6.5, not a game capability by itself.
class RayTracingBuild {
public:
	class BottomLevel {
	public:
		BottomLevel() = default;
	private:
		friend class RayTracingBuild;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		std::shared_ptr<const void> owner;
	};

	struct Instance {
		// Row-major object-to-world transform (three rows, four columns).
		std::array<float, 12> transform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
		BottomLevel geometry;
		UINT mask = 0xff;
		UINT id = 0;
	};

	class TopLevel {
	public:
		TopLevel() = default;
	private:
		friend class RayTracingBuild;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dependencies;
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		std::shared_ptr<const void> owner;
	};

	explicit RayTracingBuild(ViewportRenderer& viewport);
	RayTracingBuild(const RayTracingBuild&) = delete;
	RayTracingBuild& operator=(const RayTracingBuild&) = delete;

	// Accepts stock indexed opaque POSITION3 geometry. Geometry inputs must
	// be in NON_PIXEL_SHADER_RESOURCE (GENERIC_READ also qualifies) when
	// recorded and when the build executes.
	BottomLevel recordBottomLevel(const std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& geometry,
		ID3D12Resource& vertices, ID3D12Resource& indices);
	// A cache may probe old results but must rebuild those from a
	// discarded recording or from a different native builder.
	bool canReuseBottomLevel(const BottomLevel& bottom) const noexcept;
	// Nonempty list; obtain BLAS from this builder, current list or an
	// already accepted submission on the same queue.
	TopLevel recordTopLevel(const std::vector<Instance>& instances);
	// Acquire on every consuming recording, before binding a root SRV.
	// Retains the TLAS and every referenced BLAS to this frame slot's fence.
	struct QueryLease {
		ID3D12GraphicsCommandList* commands;
		D3D12_GPU_VIRTUAL_ADDRESS address;
	};
	// Bind and issue the query only on the returned list, before this
	// recording is submitted, discarded, or replaced by a new recording.
	QueryLease retainForQuery(const TopLevel& top);

private:
	Microsoft::WRL::ComPtr<ID3D12Device5> _device;
	ViewportRenderer& _viewport;
	FrameUpload& _frame;
	std::shared_ptr<const void> _identity;
};

} // namespace graphics::directx12
