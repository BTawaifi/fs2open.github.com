#include "engine_buffer_hooks.h"
#include "graphics/2d.h"

namespace graphics::directx12 {
namespace {

BufferStore::Usage convertUsage(BufferUsageHint hint)
{
	switch (hint) {
	case BufferUsageHint::Static: return BufferStore::Usage::Static;
	case BufferUsageHint::Dynamic: return BufferStore::Usage::Dynamic;
	case BufferUsageHint::Streaming: return BufferStore::Usage::Streaming;
	case BufferUsageHint::PersistentMapping: return BufferStore::Usage::Persistent;
	}
	throw std::invalid_argument("Unknown D3D12 engine buffer usage");
}

} // namespace

void installBufferHooks(screen& dispatch, BufferStore& store)
{
	dispatch.gf_create_buffer = [&store](BufferType, BufferUsageHint hint, bool rayTracing) {
		if (rayTracing) {
			throw std::invalid_argument("D3D12 ray tracing buffers are not enabled");
		}
		return gr_buffer_handle(store.create(convertUsage(hint)));
	};
	dispatch.gf_delete_buffer = [&store](gr_buffer_handle h) { store.erase(h.value()); };
	dispatch.gf_update_buffer_data = [&store](gr_buffer_handle h, size_t bytes, const void* data) {
		store.replace(h.value(), bytes, data);
	};
	dispatch.gf_update_buffer_data_offset = [&store](gr_buffer_handle h, size_t offset, size_t bytes, const void* data) {
		store.update(h.value(), offset, bytes, data);
	};
	dispatch.gf_map_buffer = [&store](gr_buffer_handle h) { return store.map(h.value()); };
	dispatch.gf_flush_mapped_buffer = [&store](gr_buffer_handle h, size_t offset, size_t bytes) {
		store.flush(h.value(), offset, bytes);
	};
}

} // namespace graphics::directx12
