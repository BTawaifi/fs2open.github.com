#pragma once

// True while a render target is entered from the middle of the scene pass and has to hand control back to the scene
// afterwards, not to the screen. Set by the lens-map pass in render/batching.cpp around its bm_set_render_target calls.
extern bool Render_target_returns_to_scene;
