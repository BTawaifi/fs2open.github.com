#pragma once

#include "globalincs/pstypes.h"
#include "raytracing_build.h"
#include "buffer_store.h"

namespace graphics::directx12 {

// Collects the same opaque casters as the stock Vulkan shadow scene. Not
// called by normal rendering until the DX12 shader and runtime gate land.
class RayTracingShadowScene {
public:
	struct Result {
		vec3d origin;
		std::size_t instanceCount = 0;
		std::size_t newBottomLevelCount = 0;
		std::size_t reusedBottomLevelCount = 0;
		RayTracingBuild::TopLevel top;
	};

	RayTracingShadowScene(ViewportRenderer& viewport, BufferStore& buffers);
	~RayTracingShadowScene();
	// Once per acquired viewport frame, at the normal stock shadow-scene
	// build point. A scene without casters returns an empty optional.
	std::optional<Result> record();
	RayTracingBuild::QueryLease retainForQuery(const Result& scene);

private:
	class Collection;
	struct PersistentCache;
	ViewportRenderer& _viewport;
	BufferStore& _buffers;
	RayTracingBuild _build;
	std::unique_ptr<PersistentCache> _cache;
};

} // namespace graphics::directx12
