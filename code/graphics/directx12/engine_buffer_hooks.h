#pragma once

#include "buffer_store.h"

struct screen;

namespace graphics::directx12 {

// Install actual shared engine allocation callbacks into the backend's own
// dispatch table. The table cannot outlive the store. This does not register an
// incomplete renderer as selectable or replace the OpenGL/Vulkan callbacks.
void installBufferHooks(screen& dispatch, BufferStore& store);

} // namespace graphics::directx12
