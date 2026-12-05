#include "raytracing_scene.h"

#include "raytracing_geometry.h"
#include "viewport.h"

#include "asteroid/asteroid.h"
#include "debris/debris.h"
#include "globalincs/systemvars.h"
#include "graphics/shadows.h"
#include "model/model.h"
#include "model/modelrender.h"
#include "object/object.h"
#include "render/3d.h"
#include "ship/ship.h"
#include "ship/ship_flags.h"

#include <algorithm>
#include <map>

namespace graphics::directx12 {
namespace {

std::array<float, 12> objectToWorld(const matrix& orientation, const vec3d& position)
{
	// The engine stores basis vectors in rows. Local-to-world uses them
	// as columns (vm_vec_unrotate), the same mapping as Vulkan's TLAS.
	const auto& basis = orientation.vec;
	return {
		basis.rvec.xyz.x, basis.uvec.xyz.x, basis.fvec.xyz.x, position.xyz.x,
		basis.rvec.xyz.y, basis.uvec.xyz.y, basis.fvec.xyz.y, position.xyz.y,
		basis.rvec.xyz.z, basis.uvec.xyz.z, basis.fvec.xyz.z, position.xyz.z
	};
}

bool sameTriangles(const D3D12_RAYTRACING_GEOMETRY_DESC& left, const D3D12_RAYTRACING_GEOMETRY_DESC& right)
{
	if (left.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES || right.Type != left.Type ||
		left.Flags != right.Flags) {
		return false;
	}
	const auto& a = left.Triangles;
	const auto& b = right.Triangles;
	return a.Transform3x4 == b.Transform3x4 && a.IndexFormat == b.IndexFormat && a.VertexFormat == b.VertexFormat &&
		a.IndexCount == b.IndexCount && a.VertexCount == b.VertexCount && a.IndexBuffer == b.IndexBuffer &&
		a.VertexBuffer.StartAddress == b.VertexBuffer.StartAddress && a.VertexBuffer.StrideInBytes == b.VertexBuffer.StrideInBytes;
}

} // namespace

struct RayTracingShadowScene::PersistentCache {
	struct Source {
		int handle;
		std::uint64_t revision;
		Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
		bool matches(const Source& other) const noexcept
		{
			return handle == other.handle && revision == other.revision && buffer.Get() == other.buffer.Get();
		}
	};
	struct Entry {
		Source vertex, index;
		std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> triangles;
		RayTracingBuild::BottomLevel bottom;

		bool matches(const Source& v, const Source& i, const std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& current) const
		{
			return vertex.matches(v) && index.matches(i) &&
				std::equal(triangles.begin(), triangles.end(), current.begin(), current.end(), sameTriangles);
		}
	};
	// Full polymodel id includes the load signature, not just the slot.
	std::map<std::pair<int, int>, Entry> entries;
};

class RayTracingShadowScene::Collection {
public:
	Collection(ViewportRenderer& viewport, BufferStore& buffers, RayTracingBuild& build, PersistentCache& cache,
		const vec3d& eye)
		: _viewport(viewport), _buffers(buffers), _build(build), _cache(cache), _origin(eye) {}

	std::optional<RayTracingShadowScene::Result> record()
	{
		for (int i = 0; i <= Highest_object_index; ++i) {
			auto& obj = Objects[i];
			if (obj.flags[Object::Object_Flags::Should_be_dead]) {
				continue;
			}
			switch (obj.type) {
			case OBJ_SHIP: {
				const auto& ship = Ships[obj.instance];
				if (!ship.flags[Ship::Ship_Flags::Cloaked] && ship.model_instance_num >= 0) {
					if (const auto* pmi = model_get_instance(ship.model_instance_num)) {
						addModel(pmi->model_num, pmi, obj.orient, relative(obj.pos),
							&obj == Viewer_obj ? TLAS_MASK_VIEWER_HULL : TLAS_MASK_ALL);
					}
				}
				break;
			}
			case OBJ_ASTEROID: {
				const auto& asteroid = Asteroids[obj.instance];
				const auto model = Asteroid_info[asteroid.asteroid_type].subtypes[asteroid.asteroid_subtype].model_number;
				addModel(model, nullptr, obj.orient, relative(obj.pos));
				break;
			}
			case OBJ_DEBRIS: {
				const auto& debris = Debris[obj.instance];
				if (debris.flags[Debris_Flags::Used] && debris.model_num >= 0) {
					if (const auto* model = model_get(debris.model_num)) {
						addDebris(*model, debris, obj);
					}
				}
				break;
			}
			case OBJ_RAW_POF:
			case OBJ_PROP: {
				const auto model = object_get_model_num(&obj);
				const auto instance = object_get_model_instance_num(&obj);
				addModel(model, instance < 0 ? nullptr : model_get_instance(instance), obj.orient, relative(obj.pos));
				break;
			}
			default:
				break;
			}
		}
		addCockpit();
		// Stop pinning unseen/removed geometry. Prior TLAS builds and
		// queries retain their own transitive BLAS leases until the fence.
		for (auto it = _cache.entries.begin(); it != _cache.entries.end();) {
			if (_geometry.find(it->first) == _geometry.end()) {
				it = _cache.entries.erase(it);
			} else {
				++it;
			}
		}
		if (_instances.empty()) {
			return std::nullopt;
		}
		return RayTracingShadowScene::Result{
			_origin, _instances.size(), _newBottomLevelCount, _reusedBottomLevelCount, _build.recordTopLevel(_instances)};
	}

private:
	vec3d relative(const vec3d& world) const
	{
		vec3d result;
		vm_vec_sub(&result, &world, &_origin);
		return result;
	}

	static bool hidden(const polymodel& model, const polymodel_instance* pmi, int submodel)
	{
		return submodel < 0 || submodel >= model.n_models ||
			(pmi && pmi->submodel[submodel].blown_off) ||
			model.submodel[submodel].flags[Model::Submodel_flags::Is_thruster];
	}

	static bool passesDetailBox(const polymodel& model, int submodel, const matrix& orient, const vec3d& position)
	{
		// Eye is zero in this TLAS frame; adjust to the submodel's local view.
		vec3d eyeOffset = position;
		vm_vec_negate(&eyeOffset);
		vec3d localEye;
		vm_vec_rotate(&localEye, &eyeOffset, &orient);
		return model_render_check_detail_box(&localEye, &model, submodel, 0);
	}

	const std::optional<RayTracingBuild::BottomLevel>& bottom(const polymodel& model, int submodel)
	{
		const auto key = std::make_pair(model.id, submodel);
		auto [it, fresh] = _geometry.try_emplace(key);
		if (!fresh) {
			return it->second;
		}
		const auto& mesh = model.submodel[submodel].buffer;
		const auto vertices = model.vert_source.Vbuffer_handle;
		const auto indices = model.vert_source.Ibuffer_handle;
		if (!(mesh.flags & VB_FLAG_POSITION) || mesh.tex_buf.empty() ||
			!vertices.isValid() || !indices.isValid() ||
			_buffers.data(vertices.value()).empty() || _buffers.data(indices.value()).empty()) {
			_cache.entries.erase(key);
			return it->second;
		}

		auto& frame = _viewport.transientUpload();
		auto* commands = _viewport.activeFrame()->commands;
		const auto v = _buffers.bind(vertices.value(), commands, frame);
		const auto i = _buffers.bind(indices.value(), commands, frame);
		auto triangles = stockRayTracingTriangles(model, mesh, v, i);
		if (triangles.empty()) {
			_cache.entries.erase(key);
			return it->second;
		}

		// Stock POF animation is rigid and belongs in the TLAS. Mutable,
		// mapped and transient buffers never enter the cross-frame cache.
		const auto vertexRevision = _buffers.staticRevision(vertices.value());
		const auto indexRevision = _buffers.staticRevision(indices.value());
		if (vertexRevision && indexRevision) {
			const PersistentCache::Source vertex{vertices.value(), *vertexRevision, v.resource};
			const PersistentCache::Source index{indices.value(), *indexRevision, i.resource};
			auto previous = _cache.entries.find(key);
			if (previous != _cache.entries.end() && previous->second.matches(vertex, index, triangles) &&
				_build.canReuseBottomLevel(previous->second.bottom)) {
				it->second = previous->second.bottom;
				++_reusedBottomLevelCount;
				return it->second;
			}
			// Retaining the old COM identity until replacement also excludes
			// false hits from recycling its pointer or virtual address.
			it->second = _build.recordBottomLevel(triangles, *v.resource, *i.resource);
			_cache.entries.insert_or_assign(key, PersistentCache::Entry{vertex, index, std::move(triangles), *it->second});
		} else {
			_cache.entries.erase(key);
			it->second = _build.recordBottomLevel(triangles, *v.resource, *i.resource);
		}
		++_newBottomLevelCount;
		return it->second;
	}

	void append(const polymodel& model, int submodel, const matrix& orient, const vec3d& position, UINT mask)
	{
		if (const auto& geometry = bottom(model, submodel)) {
			if (_instances.size() >= D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE) {
				throw std::out_of_range("D3D12 shadow scene exceeds the TLAS instance limit");
			}
			_instances.push_back({objectToWorld(orient, position), *geometry, mask, 0});
		}
	}

	void walk(transform_stack& stack, const polymodel& model, const polymodel_instance* pmi,
		int submodel, UINT mask, bool skipDetailBox)
	{
		if (hidden(model, pmi, submodel)) {
			return;
		}
		const auto& part = model.submodel[submodel];
		auto orient = vmd_identity_matrix;
		auto offset = part.offset;
		if (pmi) {
			const auto& animated = pmi->submodel[submodel];
			orient = animated.canonical_orient;
			vm_vec_add2(&offset, &animated.canonical_offset);
		}
		stack.push(&offset, &orient);
		const auto transform = stack.get_transform();
		matrix worldOrient;
		vec3d position;
		vm_matrix4_get_orientation(&worldOrient, &transform);
		vm_matrix4_get_offset(&position, &transform);
		if (skipDetailBox || passesDetailBox(model, submodel, worldOrient, position)) {
			append(model, submodel, worldOrient, position, mask);
			for (auto child = part.first_child; child >= 0 && child < model.n_models;
				child = model.submodel[child].next_sibling) {
				walk(stack, model, pmi, child, mask, skipDetailBox);
			}
		}
		stack.pop();
	}

	void addModel(int modelId, const polymodel_instance* pmi, const matrix& orient, const vec3d& position,
		UINT mask = TLAS_MASK_ALL, bool skipDetailBox = false)
	{
		if (modelId < 0) {
			return;
		}
		if (const auto* model = model_get(modelId)) {
			transform_stack stack;
			stack.push(&position, &orient);
			walk(stack, *model, pmi, model->detail[0], mask, skipDetailBox);
		}
	}

	void addDebris(const polymodel& model, const debris& db, const object& obj)
	{
		const auto* pmi = db.model_instance_num < 0 ? nullptr : model_get_instance(db.model_instance_num);
		const auto part = db.submodel_num;
		const auto position = relative(obj.pos);
		// Debris uses the object transform only; do not push a part offset
		// or recurse (stock submodel_render_queue behavior).
		if (!hidden(model, pmi, part) && passesDetailBox(model, part, obj.orient, position)) {
			append(model, part, obj.orient, position, TLAS_MASK_ALL);
		}
	}

	void addCockpit()
	{
		const auto* viewer = Viewer_obj;
		if (!viewer || viewer->type != OBJ_SHIP || viewer->instance < 0) {
			return;
		}
		const auto& ship = Ships[viewer->instance];
		const auto* info = &Ship_info[ship.ship_info_index];
		if (!shadows_cockpit_casts_shadow(info)) {
			return;
		}
		const auto* pmi = ship.cockpit_model_instance < 0 ? nullptr : model_get_instance(ship.cockpit_model_instance);
		auto position = relative(viewer->pos);
		const auto offset = ship_cockpit_render_offset(info, viewer);
		vm_vec_add2(&position, &offset);
		addModel(info->cockpit_model_num, pmi, viewer->orient, position, TLAS_MASK_ALL, true);
	}

	ViewportRenderer& _viewport;
	BufferStore& _buffers;
	RayTracingBuild& _build;
	PersistentCache& _cache;
	vec3d _origin;
	// Deduplicate mutable meshes only within this collection.
	std::map<std::pair<int, int>, std::optional<RayTracingBuild::BottomLevel>> _geometry;
	std::vector<RayTracingBuild::Instance> _instances;
	std::size_t _newBottomLevelCount = 0;
	std::size_t _reusedBottomLevelCount = 0;
};

RayTracingShadowScene::RayTracingShadowScene(ViewportRenderer& viewport, BufferStore& buffers)
	: _viewport(viewport), _buffers(buffers), _build(viewport), _cache(std::make_unique<PersistentCache>())
{
}

RayTracingShadowScene::~RayTracingShadowScene() = default;

std::optional<RayTracingShadowScene::Result> RayTracingShadowScene::record()
{
	if (!_viewport.activeFrame() || !_viewport.activeFrame()->commands) {
		throw std::logic_error("D3D12 shadow scene requires an acquired viewport frame");
	}
	return Collection(_viewport, _buffers, _build, *_cache, Eye_position).record();
}

RayTracingBuild::QueryLease RayTracingShadowScene::retainForQuery(const Result& scene)
{
	return _build.retainForQuery(scene.top);
}

} // namespace graphics::directx12
