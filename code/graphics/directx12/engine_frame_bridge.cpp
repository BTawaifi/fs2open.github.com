#include "engine_frame_bridge.h"
#include "engine_debug_groups.h"
#include "engine_batched_sprites.h"
#include "engine_direct_lens.h"
#include "engine_adaptive_lens_map.h"
#include "engine_imgui.h"
#include "engine_movies.h"
#include "engine_nanovg.h"
#include "engine_ordinary_distortion.h"
#include "engine_particles.h"
#include "engine_deferred_models.h"
#include "engine_deferred_lights.h"
#include "engine_model_transforms.h"
#include "deferred_ambient_pass.h"
#include "deferred_point_pass.h"
#include "deferred_directional_pass.h"
#include "engine_rocket_ui.h"
#include "shader_pack.h"

#include "bmpman/bmpman.h"
#include "cmdline/cmdline.h"
#include "graphics/matrix.h"
#include "graphics/util/uniform_structs.h"
#include "osapi/osapi.h"
#include "pngutils/pngutils.h"
#include "render/batching.h"

#include <algorithm>
#include <exception>
#include <filesystem>

extern float Gr_gamma;

namespace graphics::directx12 {
namespace {

static_assert(sizeof(EngineFrameBridge::ToneMapping) == 52);
static_assert(offsetof(EngineFrameBridge::ToneMapping, hdrPaperwhite) == 44);

StockShaderPair requireShader(StockShader kind)
{
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error("The D3D12 development frame bridge requires the audited stock shader pack");
	}
	return shader;
}

EngineForwardModels::ShaderPair modelShader(StockShader kind)
{
	const auto shader = requireShader(kind);
	return {shader.vertex, shader.pixel};
}

D3D12_VIEWPORT fullViewport(UINT width, UINT height)
{
	return {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
}

bool nonempty(D3D12_RECT area)
{
	return area.left < area.right && area.top < area.bottom;
}

float normalized(int value)
{
	return std::clamp(value, 0, 255) / 255.0f;
}

} // namespace

EngineFrameBridge::EngineFrameBridge(SDL_Window* window, screen& dispatch, Options options)
	: _dispatch(dispatch), _options(std::move(options)), _viewport(window, _options.warp, _options.debug)
{
	const auto device = _viewport.device().gpu.Get();
	const auto primitive = requireShader(StockShader::DefaultMaterial);
	_primitives = std::make_unique<EnginePrimitives>(device, primitive.vertex, primitive.pixel,
		[this](bool needsDepthStencil) { return primitiveTarget(needsDepthStencil); });
	_batchedSprites = std::make_unique<EngineBatchedSprites>(device, _primitives->buffers(), _primitives->bitmaps());
	_rocketUI = std::make_unique<EngineRocketUI>(device, _primitives->buffers(), _primitives->bitmaps());
	_nanoVG = std::make_unique<EngineNanoVG>(device, _primitives->buffers(), _primitives->uniforms(), _primitives->bitmaps());
	_movies = std::make_unique<EngineMovies>(device, _primitives->buffers(), _primitives->bitmaps());
	_models = std::make_unique<EngineForwardModels>(device, _primitives->buffers(), _primitives->uniforms(),
		_primitives->bitmaps(), modelShader(StockShader::ForwardDiffuse), modelShader(StockShader::ForwardDiffuseHdr),
		modelShader(StockShader::ForwardLit), modelShader(StockShader::ForwardLitHdr),
		[this] { return modelTarget(); });
	if (_options.directLens) {
		_directLens = std::make_unique<EngineDirectLens>(device, _primitives->buffers(), _primitives->bitmaps());
	}
	if (_options.adaptiveLensMapDivisor) {
		if (!_directLens || _options.adaptiveLensMapDivisor > 16) {
			throw std::invalid_argument("D3D12 adaptive lens map needs the private direct lens and a valid divisor");
		}
		_adaptiveLensMap = std::make_unique<EngineAdaptiveLensMap>(device, _primitives->buffers());
	}
	if (_options.adaptiveExactEntry) {
		if (!_adaptiveLensMap) {
			throw std::invalid_argument("D3D12 exact lens entry needs the private transport map");
		}
		_adaptiveEntryMap = std::make_unique<EngineAdaptiveLensMap>(device, _primitives->buffers(),
			EngineAdaptiveLensMap::Kind::EntryDepth);
	}
	if (_options.ordinaryDistortion) {
		_ordinaryDistortion = std::make_unique<EngineOrdinaryDistortion>(device, _primitives->buffers(), _primitives->bitmaps());
	}
	if (_options.imgui) {
		_imgui = std::make_unique<EngineImGui>(_viewport.device(), window);
	}
	if (_options.softParticles) {
		_particles = std::make_unique<EngineParticles>(device, _primitives->buffers(), _primitives->bitmaps());
	}
	if (_options.deferredAmbient) {
		_modelTransforms = std::make_unique<EngineModelTransforms>();
		_deferredModels = std::make_unique<EngineDeferredModels>(device, _primitives->buffers(),
			_primitives->uniforms(), _primitives->bitmaps(), *_modelTransforms);
		_deferredAmbient = std::make_unique<DeferredAmbientPass>(device);
		if (_options.stockSceneDeferredLights || _options.deferredPointLights || _options.deferredConeLights || _options.deferredTubeLights) {
			_deferredPoint = std::make_unique<DeferredPointPass>(device);
		}
		if (_options.stockSceneDeferredLights || _options.deferredDirectionalLights) {
			_deferredDirectional = std::make_unique<DeferredDirectionalPass>(device);
		}
	}
	const auto copy = requireShader(StockShader::SceneCopy);
	const auto tone = requireShader(StockShader::ToneMap);
	_copy = std::make_unique<FullscreenPass>(device, CompositionTarget::Format, 0, copy.vertex, copy.pixel);
	_tone = std::make_unique<FullscreenPass>(device, CompositionTarget::Format, sizeof(ToneMapping),
		tone.vertex, tone.pixel);
	try {
		install();
	} catch (...) {
		restoreCallbacks();
		throw;
	}
}

EngineFrameBridge::~EngineFrameBridge()
{
	try {
		discardFrame();
	} catch (...) {
		// A removed device can reject closing the command list. Viewport
		// destruction still owns queue retirement.
	}
	restoreCallbacks();
}

void EngineFrameBridge::restoreCallbacks() noexcept
{
	for (auto it = _restore.rbegin(); it != _restore.rend(); ++it) {
		(*it)();
	}
	_restore.clear();
}

void EngineFrameBridge::install()
{
	remember(_dispatch.gf_create_buffer);
	remember(_dispatch.gf_delete_buffer);
	remember(_dispatch.gf_update_buffer_data);
	remember(_dispatch.gf_update_buffer_data_offset);
	remember(_dispatch.gf_map_buffer);
	remember(_dispatch.gf_flush_mapped_buffer);
	remember(_dispatch.gf_bind_uniform_buffer);
	remember(_dispatch.gf_sync_fence);
	remember(_dispatch.gf_sync_wait);
	remember(_dispatch.gf_sync_delete);
	remember(_dispatch.gf_bm_init);
	remember(_dispatch.gf_bm_create);
	remember(_dispatch.gf_bm_data);
	remember(_dispatch.gf_bm_free_data);
	remember(_dispatch.gf_bm_make_render_target);
	remember(_dispatch.gf_bm_set_render_target);
	remember(_dispatch.gf_update_texture);
	remember(_dispatch.gf_bm_page_in_start);
	remember(_dispatch.gf_bm_page_in_end);
	remember(_dispatch.gf_preload);
	remember(_dispatch.gf_push_debug_group);
	remember(_dispatch.gf_pop_debug_group);
	remember(_dispatch.gf_render_primitives);
	remember(_dispatch.gf_render_primitives_batched);
	remember(_dispatch.gf_render_rocket_primitives);
	remember(_dispatch.gf_render_nanovg);
	remember(_dispatch.gf_render_movie);
	remember(_dispatch.gf_render_model);
	remember(_dispatch.gf_deferred_lighting_begin);
	remember(_dispatch.gf_deferred_lighting_end);
	remember(_dispatch.gf_deferred_lighting_finish);
	remember(_dispatch.gf_update_transform_buffer);
	remember(_dispatch.gf_render_primitives_distortion);
	remember(_dispatch.gf_render_primitives_particle);
	remember(_dispatch.gf_save_screen);
	remember(_dispatch.gf_restore_screen);
	remember(_dispatch.gf_free_screen);
	remember(_dispatch.gf_imgui_new_frame);
	remember(_dispatch.gf_imgui_render_draw_data);
	remember(_dispatch.gf_setup_frame);
	remember(_dispatch.gf_flip);
	remember(_dispatch.gf_print_screen);
	remember(_dispatch.gf_scene_texture_begin);
	remember(_dispatch.gf_scene_texture_end);
	remember(_dispatch.gf_copy_effect_texture);
	remember(_dispatch.gf_alcubierre_lens_support);
	remember(_dispatch.gf_set_clear_color);
	remember(_dispatch.gf_clear);
	remember(_dispatch.gf_clear_states);
	remember(_dispatch.gf_zbuffer_clear);
	remember(_dispatch.gf_zbuffer_get);
	remember(_dispatch.gf_zbuffer_set);
	remember(_dispatch.gf_stencil_set);
	remember(_dispatch.gf_stencil_clear);
	remember(_dispatch.gf_set_color_buffer);
	_restore.emplace_back([previous = gr_stencil_mode] { gr_stencil_mode = previous; });
	remember(_dispatch.gf_alpha_mask_set);
	remember(_dispatch.gf_set_viewport);
	_restore.emplace_back([this, previous = _dispatch.current_clear_color] { _dispatch.current_clear_color = previous; });
	_restore.emplace_back([enabled = gr_zbuffering, mode = gr_zbuffering_mode, global = gr_global_zbuffering] {
		gr_zbuffering = enabled;
		gr_zbuffering_mode = mode;
		gr_global_zbuffering = global;
	});

	// This bridge's non-scene destination is SDR, including boxed model
	// previews. The scene can temporarily advertise HDR to the model packer.
	_restore.emplace_back([hdr = High_dynamic_range] { High_dynamic_range = hdr; });
	High_dynamic_range = false;
	_primitives->install(_dispatch);
	_models->install(_dispatch);
	if (_deferredAmbient && _deferredModels) {
		installDeferred();
	}
	_dispatch.gf_bm_page_in_start = [this] { _primitives->bitmaps().beginPreload(_viewport.device().graphicsQueue.Get()); };
	_dispatch.gf_bm_page_in_end = [this] { _primitives->bitmaps().endPreload(); };
	_dispatch.gf_preload = [this](int handle, int aa) {
		return _phase == Phase::Idle ? _primitives->bitmaps().preload(handle, aa) : 0;
	};
	_dispatch.gf_render_primitives_batched = [this](batched_bitmap_material* material, primitive_type type,
		vertex_layout* layout, int first, int count, gr_buffer_handle buffer) {
		if (!count) {
			return;
		}
		if (!material || !layout) {
			throw std::invalid_argument("D3D12 stock batched sprite requires material and layout");
		}
		const auto stencil = _primitives->stencilMode();
		const auto draw = primitiveTarget(stencil != GR_STENCIL_NONE || material->is_stencil_enabled() ||
			material->get_depth_mode() != ZBUFFER_TYPE_NONE);
		if (draw) {
			if (material->get_layer_filter() && material->get_layer_map() == EngineBatchedSprites::CurrentPrivateEntry &&
				_phase == Phase::Scene && !_bitmapTarget && _entryReady &&
				_adaptiveEntryMap && _adaptiveBubble) {
				const EngineBatchedSprites::EntryLayer layer{*_adaptiveEntryMap, *_adaptiveBubble};
				_batchedSprites->draw(*draw, *material, type, *layout, first, count, buffer,
					stencil, _primitives->colorWritesEnabled(), &layer);
				return;
			}
			_batchedSprites->draw(*draw, *material, type, *layout, first, count, buffer,
				stencil, _primitives->colorWritesEnabled());
		}
	};
	_dispatch.gf_render_rocket_primitives = [this](interface_material* material, primitive_type type,
		vertex_layout* layout, int count, gr_buffer_handle vertices, gr_buffer_handle indices) {
		if (!count) {
			return;
		}
		if (!material || !layout) {
			throw std::invalid_argument("D3D12 Rocket UI requires material and layout");
		}
		const auto stencil = _primitives->stencilMode();
		const auto draw = primitiveTarget(stencil != GR_STENCIL_NONE || material->is_stencil_enabled());
		if (draw) {
			const auto width = _bitmapTarget ? _bitmapTarget->width : draw->recording.width;
			const auto height = _bitmapTarget ? _bitmapTarget->height : draw->recording.height;
			_rocketUI->draw(*draw, *material, type, *layout, count, vertices, indices, _dispatch.max_w,
				_dispatch.max_h, width, height, _primitives->colorWritesEnabled(), stencil);
		}
	};
	_dispatch.gf_render_nanovg = [this](nanovg_material* material, primitive_type type, vertex_layout* layout,
		int first, int count, gr_buffer_handle buffer) {
		if (!count) {
			return;
		}
		if (!material || !layout || _bitmapTarget) {
			throw std::invalid_argument("D3D12 NanoVG requires a material, layout and onscreen target");
		}
		// The NanoVG uniform block carries its own scissor.
		if (const auto draw = primitiveTarget(material->is_stencil_enabled(), true)) {
			_nanoVG->draw(*draw, *material, type, *layout, first, count, buffer, draw->recording.width,
				draw->recording.height, _primitives->colorWritesEnabled());
		}
	};
	_dispatch.gf_render_movie = [this](movie_material* material, primitive_type type, vertex_layout* layout,
		int count, gr_buffer_handle buffer, std::size_t offset) {
		if (!count) {
			return;
		}
		if (!material || !layout || _bitmapTarget || _primitives->stencilMode() != GR_STENCIL_NONE) {
			throw std::invalid_argument("D3D12 movie draw requires stock onscreen, non-stencil state");
		}
		if (const auto draw = primitiveTarget(false)) {
			_movies->draw(*draw, *material, type, *layout, count, buffer, offset, _dispatch.max_w, _dispatch.max_h,
				draw->recording.width, draw->recording.height, _primitives->colorWritesEnabled());
		}
	};
	_dispatch.gf_sync_fence = [this]() -> gr_sync {
		auto owned = std::make_unique<SwapChain::Checkpoint>(_viewport.synchronizationPoint());
		const auto token = owned.get();
		_syncs.emplace(token, std::move(owned));
		return token;
	};
	_dispatch.gf_sync_wait = [this](gr_sync token, std::uint64_t timeoutNs) {
		const auto it = _syncs.find(token);
		return !token || (it != _syncs.end() && it->second->wait(timeoutNs));
	};
	_dispatch.gf_sync_delete = [this](gr_sync token) { _syncs.erase(token); };
	_dispatch.gf_bm_set_render_target = [this](int handle, int face) { return setBitmapTarget(handle, face); };
	// Shared debug scopes can span lazy acquisition and multiple native passes.
	if (_options.debug) {
		_debugGroups = std::make_unique<EngineDebugGroups>();
		_dispatch.gf_push_debug_group = [this](const char* name) noexcept { _debugGroups->push(name); };
		_dispatch.gf_pop_debug_group = [this]() noexcept { _debugGroups->pop(); };
	} else {
		_dispatch.gf_push_debug_group = [](const char*) {};
		_dispatch.gf_pop_debug_group = [] {};
	}
	_dispatch.gf_setup_frame = [this] { setupFrame(); };
	_dispatch.gf_flip = [this] { flip(); };
	_dispatch.gf_save_screen = [this] {
		if (_savedComposition && _savedComposition->discarded()) {
			_savedComposition.reset();
		}
		if (_savedComposition || _phase == Phase::Scene || _bitmapTarget || !acquire()) {
			return -1;
		}
		if (_phase == Phase::Ready && !_clears.empty()) {
			beginComposition();
		}
		_savedComposition = _viewport.captureSavedComposition();
		if (!_savedComposition) {
			return -1;
		}
		_savedCompositionId = _savedCompositionId == INT_MAX ? 1 : _savedCompositionId + 1;
		return _savedCompositionId;
	};
	_dispatch.gf_restore_screen = [this](int id) {
		if (_phase == Phase::Scene || _bitmapTarget || (id >= 0 && _savedComposition && id != _savedCompositionId)) {
			throw std::logic_error("D3D12 screen restore requires a matching onscreen composition");
		}
		gr_reset_clip();
		if (!_savedComposition) {
			clearColor();
			return;
		}
		if (!acquire()) {
			return;
		}
		if (_phase == Phase::Ready) {
			beginComposition();
		}
		if (!_viewport.restoreSavedComposition(*_savedComposition, *_copy)) {
			clearColor();
		}
	};
	_dispatch.gf_free_screen = [this](int id) {
		if (_savedComposition && (id < 0 || id == _savedCompositionId)) {
			_savedComposition.reset();
		}
	};
	_dispatch.gf_print_screen = [this](const char* name) {
		if (!name || !*name || name[0] == '.' || std::string_view(name).find_first_of("/\\:") != std::string_view::npos) {
			throw std::invalid_argument("D3D12 screenshot requires a plain filename");
		}
		_pendingScreenshot = name;
	};
	_dispatch.gf_scene_texture_begin = [this] { beginScene(); };
	_dispatch.gf_scene_texture_end = [this] { endScene(); };
	// Capture the ordinary scene even when there is no lens. Dedicated
	// lens snapshots are only needed when shared batching queues a bubble.
	_dispatch.gf_copy_effect_texture = [this](EffectSnapshotMode mode) {
		if (_phase == Phase::Scene && !_skipped && !_bitmapTarget) {
			_adaptiveBubble = nullptr;
			_adaptiveReady = false;
			_entryReady = false;
			_viewport.captureEffectSnapshot(batching_warp_bubbles_queued(), mode == EffectSnapshotMode::LensRefresh);
		}
	};
	_dispatch.gf_alcubierre_lens_support = [this] {
		return _directLens && _phase == Phase::Scene && !_skipped && !_bitmapTarget
			? AlcubierreLensSupport::DirectOnly : AlcubierreLensSupport::Unavailable;
	};
	if (_directLens || _ordinaryDistortion) {
		_dispatch.gf_render_primitives_distortion = [this](distortion_material* material, primitive_type type,
			vertex_layout* layout, int first, int count, gr_buffer_handle buffer) {
			if (_phase != Phase::Scene || _bitmapTarget || !material || !layout) {
				throw std::logic_error("D3D12 development direct lens requires an active stock scene");
			}
			if (_skipped) {
				return;
			}
			const auto views = _viewport.activeSceneGeometry();
			const auto snapshot = material->get_warp_bubble()
				? _viewport.sampledLensSnapshot() : _viewport.sampledEffectSnapshot();
			const std::array<int, 4> full{0, 0, _dispatch.max_w, _dispatch.max_h};
			if (!snapshot || !views || (_viewportRegion && *_viewportRegion != full) ||
				_primitives->stencilMode() != GR_STENCIL_NONE || !_primitives->colorWritesEnabled()) {
				throw std::logic_error("D3D12 development direct lens requires a captured full scene");
			}
			const auto scissor = clip(views->width, views->height);
			const bool glClip = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL;
			if (material->get_warp_bubble() && _directLens) {
				if (_adaptiveLensMap && material->get_lens_pass() == 0) {
					const auto divisor = _options.adaptiveLensMapDivisor;
					const int width = static_cast<int>((views->width + divisor - 1) / divisor);
					const int height = static_cast<int>((views->height + divisor - 1) / divisor);
					if (_adaptiveBubble != material->get_warp_bubble()) {
						_adaptiveBubble = material->get_warp_bubble();
						_adaptiveReady = false;
						_entryReady = false;
						auto writer = *material;
						writer.set_lens_pass(1, width, height);
						writer.set_blend_mode(ALPHA_BLEND_NONE);
						writer.set_depth_mode(ZBUFFER_TYPE_NONE);
						try {
							_adaptiveLensMap->write(*_viewport.activeFrame(), _viewport.transientUpload(),
								_viewport.transientDescriptors(), glClip, writer, type, *layout, first, count, buffer);
							_adaptiveReady = true;
						} catch (const HResultError& error) {
							if (error.code() != DXGI_ERROR_UNSUPPORTED && error.code() != E_OUTOFMEMORY) {
								throw;
							}
						}
						if (_adaptiveReady && _adaptiveEntryMap) {
							writer.set_lens_pass(3, static_cast<int>(views->width), static_cast<int>(views->height));
							try {
								_adaptiveEntryMap->write(*_viewport.activeFrame(), _viewport.transientUpload(),
									_viewport.transientDescriptors(), glClip, writer, type, *layout, first, count, buffer);
								_entryReady = true;
							} catch (const HResultError& error) {
								if (error.code() != DXGI_ERROR_UNSUPPORTED && error.code() != E_OUTOFMEMORY) {
									throw;
								}
							}
						}
					}
					if (_adaptiveReady) {
						auto resolve = *material;
						resolve.set_lens_pass(_entryReady ? 4 : 2, width, height);
						_directLens->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
							*views, scissor, glClip, *snapshot, resolve, type, *layout, first, count, buffer,
							ENVMAP > 0 ? ENVMAP : -1, _adaptiveLensMap.get(), _entryReady ? _adaptiveEntryMap.get() : nullptr);
						return;
					}
				}
				_directLens->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
					*views, scissor, glClip, *snapshot, *material, type, *layout, first, count, buffer, ENVMAP > 0 ? ENVMAP : -1);
			} else if (!material->get_warp_bubble() && _ordinaryDistortion) {
				_ordinaryDistortion->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
					*views, scissor, glClip, *snapshot, *material, type, *layout, first, count, buffer);
			} else {
				throw std::logic_error("This stock distortion draw is not enabled in the D3D12 private renderer");
			}
		};
	}
	if (_imgui) {
		_dispatch.gf_imgui_new_frame = [this] { _imgui->newFrame(); };
		_dispatch.gf_imgui_render_draw_data = [this] {
			if (_bitmapTarget || _phase == Phase::Scene || !acquire()) {
				return;
			}
			if (_phase == Phase::Ready) {
				beginComposition();
			}
			_imgui->draw(_viewport.activeComposition().value(), _viewport.synchronizationPoint());
		};
	}
	if (_particles) {
		_dispatch.gf_render_primitives_particle = [this](particle_material* material, primitive_type type, vertex_layout* layout,
			int first, int count, gr_buffer_handle buffer) {
			if (!count || _skipped) {
				return;
			}
			const std::array<int, 4> full{0, 0, _dispatch.max_w, _dispatch.max_h};
			if (!material || !layout || _phase != Phase::Scene || _bitmapTarget ||
				(_viewportRegion && *_viewportRegion != full) ||
				_primitives->stencilMode() != GR_STENCIL_NONE || !_primitives->colorWritesEnabled()) {
				throw std::logic_error("D3D12 soft particle draw requires a full active scene");
			}
			const auto views = _viewport.activeSceneGeometry().value();
			const auto sampled = _viewport.beginParticleDepth();
			try {
				_particles->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
					views, clip(views.width, views.height),
					_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL, _sceneTone.has_value(),
					sampled, *material, type, *layout, first, count, buffer);
			} catch (...) {
				_viewport.endParticleDepth();
				throw;
			}
			_viewport.endParticleDepth();
		};
	}
	_dispatch.gf_clear = [this] { clearColor(); };
	_dispatch.gf_clear_states = [this] {
		// Shared batching ends by resetting draw state. Cull, fill and
		// depth bias are already drawn from each D3D12 material's PSO.
		gr_zbuffering = gr_global_zbuffering = 1;
		gr_zbuffering_mode = GR_ZBUFF_READ;
		_alphaThreshold = 0;
		_primitives->resetOutputState();
		_primitives->uniforms().clearBindings();
		gr_matrix_on_frame();
	};
	_dispatch.gf_set_clear_color = [this](int red, int green, int blue) {
		auto& color = _dispatch.current_clear_color;
		color.red = static_cast<ubyte>(std::clamp(red, 0, 255));
		color.green = static_cast<ubyte>(std::clamp(green, 0, 255));
		color.blue = static_cast<ubyte>(std::clamp(blue, 0, 255));
		color.alpha = 255;
	};
	_dispatch.gf_zbuffer_clear = [this](int enable) { clearDepth(enable); };
	_dispatch.gf_stencil_clear = [this] {
		if (!acquire()) {
			return;
		}
		D3D12_CPU_DESCRIPTOR_HANDLE depth{};
		if (_bitmapTarget) {
			depth = _bitmapTarget->dsv;
		} else if (_phase == Phase::Scene) {
			depth = _viewport.activeSceneGeometry()->depth;
		} else if (_phase == Phase::Composition) {
			depth = _viewport.useCompositionDepth();
		} else {
			_clearStencil = true;
			return;
		}
		if (depth.ptr) {
			_viewport.activeFrame()->commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
		}
	};
	_dispatch.gf_zbuffer_get = [] { return gr_global_zbuffering ? gr_zbuffering_mode : GR_ZBUFF_NONE; };
	_dispatch.gf_zbuffer_set = [](int mode) {
		const int previous = gr_zbuffering_mode;
		gr_zbuffering_mode = mode;
		gr_zbuffering = mode != GR_ZBUFF_NONE;
		return previous;
	};
	_dispatch.gf_alpha_mask_set = [this](int enable, float threshold) {
		_alphaThreshold = enable ? threshold : 0.0f;
		return enable; // same deprecated-mode return contract as GL and Vulkan
	};
	_dispatch.gf_set_viewport = [this](int x, int y, int width, int height) {
		_viewportRegion = {x, y, width, height};
	};
}

void EngineFrameBridge::setupFrame() const
{
	// gr_flip() calls this after submitting the previous frame. Acquisition
	// stays lazy, so a clear before scene begin cannot force menu composition.
	if (_phase != Phase::Idle) {
		throw std::logic_error("D3D12 next-frame setup requires a completed or discarded frame");
	}
}

void EngineFrameBridge::installDeferred()
{
	_dispatch.gf_update_transform_buffer = [this](void* data, std::size_t bytes) {
		_modelTransforms->update(data, bytes);
	};
	_dispatch.gf_deferred_lighting_begin = [this](bool clearNonColor) {
		if (_phase != Phase::Scene || _bitmapTarget || (!_skipped && !_sceneTone) || _deferredGeometry || _deferredLightViews) {
			throw std::logic_error("D3D12 private deferred geometry requires a fresh HDR scene");
		}
		if (!_skipped) {
			_viewport.beginDeferredGeometry(clearNonColor);
		}
		_deferredGeometry = true;
	};
	_dispatch.gf_deferred_lighting_end = [this] {
		if (!_deferredGeometry) {
			throw std::logic_error("D3D12 private deferred geometry is not active");
		}
		if (!_skipped) {
			_deferredLightViews = _viewport.beginDeferredLighting();
		}
		_deferredGeometry = false;
	};
	_dispatch.gf_deferred_lighting_finish = [this] {
		if (_skipped) {
			return;
		}
		if (!_deferredLightViews) {
			throw std::logic_error("D3D12 private deferred lighting has no G-buffer inputs");
		}
		if (_options.stockSceneDeferredLights) {
			drawStockDeferredLights(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
				_viewport.transientUpload(), *_deferredLightViews, *_deferredAmbient, *_deferredDirectional,
				*_deferredPoint, gr_view_matrix, gr_projection_matrix, gr_near_plane,
				_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			_viewport.finishDeferredLighting();
			_deferredLightViews.reset();
			return;
		}
		_deferredAmbient->draw(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
			_viewport.transientUpload(), *_deferredLightViews, *_options.deferredAmbient, gr_near_plane);
		if (_deferredDirectional) {
			for (const auto& light : _options.deferredDirectionalLights()) {
				_deferredDirectional->draw(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, light.diffuse, light.viewDirectionToLight, gr_near_plane);
			}
		}
		if (_deferredPoint && _options.deferredPointLights) {
			for (const auto& light : _options.deferredPointLights()) {
				const graphics::matrix_uniforms matrices{light.modelView, light.projection};
				_deferredPoint->draw(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, matrices, light.diffuse, light.radius,
					light.sourceRadius, gr_near_plane, _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
		}
		if (_deferredPoint && _options.deferredConeLights) {
			for (const auto& light : _options.deferredConeLights()) {
				const auto& volume = light.volume;
				const graphics::matrix_uniforms matrices{volume.modelView, volume.projection};
				_deferredPoint->drawCone(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, matrices, volume.diffuse, volume.radius,
					light.direction, light.outerAngle, light.innerAngle, light.dual, gr_near_plane,
					_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
		}
		if (_deferredPoint && _options.deferredTubeLights) {
			for (const auto& light : _options.deferredTubeLights()) {
				const auto& volume = light.volume;
				const graphics::matrix_uniforms matrices{volume.modelView, volume.projection};
				_deferredPoint->drawTube(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, matrices, volume.diffuse, volume.radius,
					volume.sourceRadius, light.segmentLength, gr_near_plane,
					_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
		}
		_viewport.finishDeferredLighting();
		_deferredLightViews.reset();
	};
	auto forward = _dispatch.gf_render_model;
	_dispatch.gf_render_model = [this, forward = std::move(forward)](model_material* material,
		indexed_vertex_source* source, vertex_buffer* mesh, std::size_t group) {
		if (!_deferredGeometry) {
			forward(material, source, mesh, group);
			return;
		}
		if (_skipped) {
			return;
		}
		if (!material || !source || !mesh || !_primitives->colorWritesEnabled() ||
			_primitives->stencilMode() != GR_STENCIL_NONE) {
			throw std::invalid_argument("Unsupported D3D12 private G-buffer model state");
		}
		const auto views = _viewport.deferredGeometryViews();
		const auto vp = drawViewport(views.width, views.height);
		const auto area = clip(views.width, views.height);
		if (vp && nonempty(area)) {
			_deferredModels->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
				views, *vp, area, _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL,
				_options.modelFrontCounterClockwise, *material, *source, *mesh, group);
		}
	};
}

bool EngineFrameBridge::acquire()
{
	if (_phase == Phase::Idle) {
		_primitives->bitmaps().flushPreloadBeforeRender();
		SwapChain::Recording recording{};
		_skipped = !_viewport.beginFrame(recording);
		if (!_skipped && _debugGroups) {
			_debugGroups->startList(recording.commands);
		}
		_phase = Phase::Ready;
	}
	return !_skipped;
}

void EngineFrameBridge::beginScene(bool clear)
{
	const bool drawable = acquire();
	if (_phase != Phase::Ready || _bitmapTarget) {
		throw std::logic_error("D3D12 scene start follows rendering already routed in this frame");
	}
	if (drawable) {
		_sceneTone = _options.toneMapping ? _options.toneMapping() : std::nullopt;
		_viewport.beginScene(clear);
		// Shared model setup reads this flag when it chooses the shader
		// material and packs its uniforms. It is scene-local, never a
		// declaration that this SDR output uses an HDR monitor swap chain.
		_previousSceneHdr = High_dynamic_range;
		High_dynamic_range = _sceneTone.has_value();
	}
	_phase = Phase::Scene;
	if (drawable) {
		const auto views = _viewport.activeSceneGeometry().value();
		flushClears(*_viewport.activeFrame(), views.color);
		if (!clear) {
			flushDepthClears(views.depth);
			if (_clearStencil) {
				_viewport.activeFrame()->commands->ClearDepthStencilView(views.depth, D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
			}
		}
	}
	_depthClears.clear();
	_clearStencil = false;
}

void EngineFrameBridge::endScene()
{
	if (_phase != Phase::Scene || _bitmapTarget) {
		throw std::logic_error("D3D12 scene end requires a corresponding scene start");
	}
	if (_previousSceneHdr) {
		High_dynamic_range = *_previousSceneHdr;
		_previousSceneHdr.reset();
	}
	if (!_skipped) {
		_viewport.endScene();
	}
	_phase = Phase::Ready;
	beginComposition();
	if (!_skipped) {
		if (_sceneTone) {
			_viewport.compositeScene(*_tone, &*_sceneTone);
		} else {
			_viewport.compositeScene(*_copy, nullptr);
		}
	}
}

void EngineFrameBridge::beginComposition()
{
	if (_phase != Phase::Ready) {
		throw std::logic_error("D3D12 menu/HUD composition requires an available frame");
	}
	if (!_skipped) {
		_viewport.beginComposition();
		const auto target = _viewport.activeComposition().value();
		flushClears(target, target.rtv);
		if (!_depthClears.empty()) {
			flushDepthClears(_viewport.useCompositionDepth());
		}
		if (_clearStencil) {
			target.commands->ClearDepthStencilView(_viewport.useCompositionDepth(), D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
		}
	}
	_clearStencil = false;
	_phase = Phase::Composition;
}

bool EngineFrameBridge::flip(std::array<std::uint8_t, 4>* readback, std::array<UINT, 2> pixelAt)
{
	try {
		auto screenshotName = std::exchange(_pendingScreenshot, {});
		if (_phase == Phase::Scene || _bitmapTarget) {
			throw std::logic_error("D3D12 flip cannot close an unfinished game scene");
		}
		if (!acquire()) {
			resetFrame();
			return false;
		}
		if (_phase == Phase::Ready) {
			beginComposition();
		}
		const float gamma = _options.gamma ? _options.gamma() : Gr_gamma;
		const bool vsync = _options.vsync ? _options.vsync() : !Cmdline_no_vsync;
		_viewport.endComposition(gamma);
		if (_debugGroups) {
			_debugGroups->finishList();
		}
		SwapChain::Screenshot screenshot;
		const bool presented = _viewport.present(vsync, readback, pixelAt, screenshotName.empty() ? nullptr : &screenshot);
		resetFrame();
		if (!screenshot.rgba.empty()) {
			for (std::size_t i = 3; i < screenshot.rgba.size(); i += 4) {
				screenshot.rgba[i] = 255;
			}
			std::error_code error;
			std::filesystem::create_directories(os_get_config_path("screenshots").c_str(), error);
			const auto relative = "screenshots/" + screenshotName + ".png";
			const auto path = os_get_config_path(relative.c_str());
			if (error || !png_write_bitmap(path.c_str(), screenshot.width, screenshot.height, false, screenshot.rgba.data())) {
				ReleaseWarning(LOCATION, "Failed to write screenshot to \"%s\".", path.c_str());
			}
		}
		return presented;
	} catch (...) {
		// A failing close/present must not leave the logical phase active.
		// Preserve the first failure if the device rejects discard as well.
		try { discardFrame(); } catch (...) {}
		throw;
	}
}

void EngineFrameBridge::resetFrame() noexcept
{
	_phase = Phase::Idle;
	_skipped = false;
	_depthClears.clear();
	_clearStencil = false;
	if (_previousSceneHdr) {
		High_dynamic_range = *_previousSceneHdr;
		_previousSceneHdr.reset();
	}
	_sceneTone.reset();
	_deferredGeometry = false;
	_deferredLightViews.reset();
	_adaptiveBubble = nullptr;
	_adaptiveReady = false;
	_entryReady = false;
	if (_modelTransforms) {
		_modelTransforms->clear();
	}
	_clears.clear();
	_viewportRegion.reset();
}

void EngineFrameBridge::discardFrame()
{
	_pendingScreenshot.clear();
	std::exception_ptr restoreError;
	if (&_dispatch == &gr_screen && _dispatch.rendering_to_texture >= 0) {
		// Restore the shared screen dimensions and orthographic projection
		// before abandoning this command list.
		try { bm_set_render_target(-1); } catch (...) { restoreError = std::current_exception(); }
	}
	_primitives->bitmaps().abandonTarget();
	_bitmapTarget.reset();
	resetFrame();
	if (_debugGroups) {
		_debugGroups->finishList();
	}
	_viewport.discardFrame();
	if (_savedComposition && _savedComposition->discarded()) {
		_savedComposition.reset();
	}
	if (restoreError) {
		std::rethrow_exception(restoreError);
	}
}

int EngineFrameBridge::setBitmapTarget(int handle, int face)
{
	auto& bitmaps = _primitives->bitmaps();
	if (handle >= 0 && (!bitmaps.canRenderTo(handle, face) || !acquire())) {
		return 0;
	}
	if (_bitmapTarget) {
		bitmaps.endTarget(*_viewport.activeFrame());
		_bitmapTarget.reset();
	}
	_viewportRegion.reset();
	if (handle >= 0) {
		_bitmapTarget = bitmaps.beginTarget(handle, *_viewport.activeFrame(), _viewport.transientUpload());
	}
	return 1;
}

D3D12_RECT EngineFrameBridge::clip(UINT width, UINT height) const
{
	const auto full = D3D12_RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
	if (_dispatch.max_w <= 0 || _dispatch.max_h <= 0) {
		return full;
	}
	// The engine's UI coordinates may be logical SDL pixels and the target
	// native pixel dimensions. Scale clipped edges, not just width/height.
	using Int = std::int64_t;
	const auto edge = [](Int p, Int source, Int target, bool last) {
		const Int scaled = std::clamp<Int>(p, 0, source) * target;
		return static_cast<LONG>((scaled + (last ? source - 1 : 0)) / source);
	};
	const Int x = static_cast<Int>(_dispatch.offset_x) + _dispatch.clip_left;
	const Int y = static_cast<Int>(_dispatch.offset_y) + _dispatch.clip_top;
	const auto left = edge(x, _dispatch.max_w, width, false);
	const auto top = edge(y, _dispatch.max_h, height, false);
	if (_dispatch.clip_width <= 0 || _dispatch.clip_height <= 0) {
		return {left, top, left, top};
	}
	return {left, top, edge(x + _dispatch.clip_width, _dispatch.max_w, width, true),
		edge(y + _dispatch.clip_height, _dispatch.max_h, height, true)};
}

std::optional<D3D12_VIEWPORT> EngineFrameBridge::drawViewport(UINT width, UINT height) const
{
	if (!_viewportRegion || _dispatch.max_w <= 0 || _dispatch.max_h <= 0) {
		return fullViewport(width, height);
	}
	const auto [x, y, w, h] = *_viewportRegion;
	if (w <= 0 || h <= 0) {
		return std::nullopt;
	}
	const auto sx = static_cast<float>(width) / _dispatch.max_w;
	const auto sy = static_cast<float>(height) / _dispatch.max_h;
	// Common matrix.cpp sends onscreen viewport coordinates with a bottom-left
	// origin, including for baseline OpenGL/Vulkan. Our render targets are
	// top-left and the D3D viewport has a positive height.
	// Stock render-to-texture viewports instead arrive with top-origin y.
	const float top = _bitmapTarget ? float(y) : float(_dispatch.max_h) - y - h;
	D3D12_VIEWPORT viewport{sx * x, sy * top, sx * w, sy * h, 0, 1};
	if (viewport.TopLeftX < D3D12_VIEWPORT_BOUNDS_MIN || viewport.TopLeftY < D3D12_VIEWPORT_BOUNDS_MIN ||
		viewport.TopLeftX + viewport.Width > D3D12_VIEWPORT_BOUNDS_MAX ||
		viewport.TopLeftY + viewport.Height > D3D12_VIEWPORT_BOUNDS_MAX) {
		throw std::out_of_range("D3D12 game viewport exceeds native coordinate bounds");
	}
	return viewport;
}

void EngineFrameBridge::flushClears(const SwapChain::Recording& frame, D3D12_CPU_DESCRIPTOR_HANDLE target)
{
	for (const auto& request : _clears) {
		frame.commands->ClearRenderTargetView(target, request.color.data(), 1, &request.area);
	}
	_clears.clear();
}

void EngineFrameBridge::clearColor()
{
	if (!acquire()) {
		return;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto area = _bitmapTarget ? clip(_bitmapTarget->width, _bitmapTarget->height) : clip(frame.width, frame.height);
	if (!nonempty(area)) {
		return;
	}
	const auto& color = _dispatch.current_clear_color;
	if (_bitmapTarget) {
		const float value[] = {normalized(color.red), normalized(color.green), normalized(color.blue), 1.0f};
		frame.commands->ClearRenderTargetView(_bitmapTarget->rtv, value, 1, &area);
		return;
	}
	_clears.push_back({{normalized(color.red), normalized(color.green), normalized(color.blue), 1.0f}, area});
	if (_phase == Phase::Scene) {
		flushClears(frame, _viewport.activeSceneGeometry().value().color);
	} else if (_phase == Phase::Composition) {
		flushClears(frame, _viewport.activeComposition().value().rtv);
	}
}

void EngineFrameBridge::flushDepthClears(D3D12_CPU_DESCRIPTOR_HANDLE depth)
{
	if (!_depthClears.empty()) {
		const auto* frame = _viewport.activeFrame();
		frame->commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0,
			static_cast<UINT>(_depthClears.size()), _depthClears.data());
		_depthClears.clear();
	}
}

void EngineFrameBridge::clearDepth(int enable)
{
	gr_zbuffering = gr_global_zbuffering = enable != 0;
	gr_zbuffering_mode = enable ? GR_ZBUFF_FULL : GR_ZBUFF_NONE;
	if (!enable || !acquire()) {
		return;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto area = _bitmapTarget ? clip(_bitmapTarget->width, _bitmapTarget->height) : clip(frame.width, frame.height);
	if (!nonempty(area)) {
		return;
	}
	if (_bitmapTarget) {
		if (_bitmapTarget->dsv.ptr) {
			frame.commands->ClearDepthStencilView(_bitmapTarget->dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &area);
		}
		return;
	}
	_depthClears.push_back(area);
	if (_phase == Phase::Scene) {
		flushDepthClears(_viewport.activeSceneGeometry().value().depth);
	} else if (_phase == Phase::Composition) {
		flushDepthClears(_viewport.useCompositionDepth());
	}
	// Otherwise the stock sequence has not declared scene or menu intent
	// yet. Queue the clear with its original clip and use the chosen target.
}

std::optional<EnginePrimitives::DrawFrame> EngineFrameBridge::primitiveTarget(bool needsDepthStencil, bool useFullTarget)
{
	if (!acquire()) {
		return std::nullopt;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto width = _bitmapTarget ? _bitmapTarget->width : frame.width;
	const auto height = _bitmapTarget ? _bitmapTarget->height : frame.height;
	const auto area = useFullTarget ? D3D12_RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)}
		: clip(width, height);
	const auto vp = useFullTarget ? std::optional<D3D12_VIEWPORT>{fullViewport(width, height)} : drawViewport(width, height);
	if (!nonempty(area) || !vp) {
		return std::nullopt;
	}
	if (_phase == Phase::Ready && !_bitmapTarget) {
		beginComposition();
	}
	const auto depthConvention = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL
		? DefaultMaterialPass::ClipDepth::OpenGL : DefaultMaterialPass::ClipDepth::ZeroToOne;
	DefaultMaterialPass::Target target{};
	if (_bitmapTarget) {
		target = {_bitmapTarget->rtv, _bitmapTarget->dsv, _bitmapTarget->format,
			_bitmapTarget->dsv.ptr ? EngineBitmaps::TargetDepthFormat : DXGI_FORMAT_UNKNOWN,
			*vp, area, High_dynamic_range, false, depthConvention, _options.primitiveFrontCounterClockwise, true};
	} else if (_phase == Phase::Scene) {
		const auto views = _viewport.activeSceneGeometry().value();
		target = {views.color, views.depth, SceneTargets::colorFormat(SceneTargets::Color::Scene),
			SceneTargets::DepthFormat, *vp, area, _sceneTone.has_value(), false,
			depthConvention, _options.primitiveFrontCounterClockwise};
	} else {
		const auto composed = _viewport.activeComposition().value();
		const auto depth = needsDepthStencil ? _viewport.useCompositionDepth() : _viewport.activeCompositionDepth();
		target = {composed.rtv, depth, CompositionTarget::Format,
			depth.ptr ? CompositionTarget::DepthFormat : DXGI_FORMAT_UNKNOWN, *vp, area, false, true,
			depthConvention, _options.primitiveFrontCounterClockwise};
	}
	return EnginePrimitives::DrawFrame{frame, _viewport.transientUpload(), _viewport.transientDescriptors(),
		target, _alphaThreshold};
}

std::optional<EngineForwardModels::Frame> EngineFrameBridge::modelTarget()
{
	if (!acquire()) {
		return std::nullopt;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto width = _bitmapTarget ? _bitmapTarget->width : frame.width;
	const auto height = _bitmapTarget ? _bitmapTarget->height : frame.height;
	const auto area = clip(width, height);
	const auto vp = drawViewport(width, height);
	if (!nonempty(area) || !vp) {
		return std::nullopt;
	}
	if (_phase == Phase::Ready && !_bitmapTarget) {
		beginComposition();
	}
	D3D12_CPU_DESCRIPTOR_HANDLE color{}, depth{};
	DXGI_FORMAT colorFormat, depthFormat;
	if (_bitmapTarget) {
		color = _bitmapTarget->rtv;
		depth = _bitmapTarget->dsv;
		colorFormat = _bitmapTarget->format;
		depthFormat = depth.ptr ? EngineBitmaps::TargetDepthFormat : DXGI_FORMAT_UNKNOWN;
	} else if (_phase == Phase::Scene) {
		const auto views = _viewport.activeSceneGeometry().value();
		color = views.color;
		depth = views.depth;
		colorFormat = SceneTargets::colorFormat(SceneTargets::Color::Scene);
		depthFormat = SceneTargets::DepthFormat;
	} else {
		color = _viewport.activeComposition().value().rtv;
		depth = _viewport.useCompositionDepth();
		colorFormat = CompositionTarget::Format;
		depthFormat = CompositionTarget::DepthFormat;
	}
	return EngineForwardModels::Frame{frame, _viewport.transientUpload(),
		_viewport.transientDescriptors(), {color, depth, *vp, area},
		colorFormat, depthFormat, _options.sourceClipDepth, _options.modelFrontCounterClockwise,
		false, _bitmapTarget.has_value(), _primitives->colorWritesEnabled(), _primitives->stencilMode(),
		_directLens && _phase == Phase::Scene && !_bitmapTarget && _sceneTone.has_value()};
}

} // namespace graphics::directx12
