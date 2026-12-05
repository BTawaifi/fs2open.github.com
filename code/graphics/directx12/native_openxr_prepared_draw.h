#pragma once

#include "native_openxr_stock_draw.h"
#include "graphics/material.h"
#include "graphics/util/uniform_structs.h"

#include <array>

namespace graphics::directx12 {

// Opaque, display-referred stock desktop title/background strip. The source
// copy is eligible only after its desktop command list actually submitted.
class NativeOpenXRTitlePanel {
private:
	friend class NativeOpenXRPreparedRenderer;
	friend class NativeOpenXRPreparedPacket;
	Microsoft::WRL::ComPtr<ID3D12Resource> _image;
	std::shared_ptr<const FrameUpload::Ticket> _desktopTicket;
	D3D12_BOX _source{};
	UINT _sourceWidth = 0, _sourceHeight = 0;
};

// One real VFNT HUD digit run from the accepted desktop command list.
class NativeOpenXRDesktopHud {
private:
	friend class NativeOpenXRPreparedRenderer;
	friend class NativeOpenXRPreparedPacket;
	std::shared_ptr<TextureUpload> _coverage;
	std::shared_ptr<const FrameUpload::Ticket> _desktopTicket;
	UINT _width = 0, _height = 0;
};

// Separate stock draw pipelines and model uniforms, on the bridge's exact
// device/queue and buffer/bitmap pool. Never installs callbacks on gr_screen
// or acquires a desktop frame. Renderer/bridge must outlive the XR session.
class NativeOpenXRPreparedRenderer {
public:
	// Private linked fixture only: fresh engine draw stores on the runtime
	// device, with no SDL window, desktop bridge or game resource heap.
	class FixtureStorage {
	public:
		explicit FixtureStorage(const NativeOpenXRBinding& binding)
			: _device(&binding.device()), _queue(&binding.graphicsQueue()), _buffers(_device.Get()), _bitmaps(_device.Get()) {}
		BufferStore& buffers() noexcept { return _buffers; }
		EngineBitmaps& bitmaps() noexcept { return _bitmaps; }
	private:
		friend class NativeOpenXRPreparedRenderer;
		Microsoft::WRL::ComPtr<ID3D12Device> _device;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
		BufferStore _buffers;
		EngineBitmaps _bitmaps;
	};

	NativeOpenXRPreparedRenderer(const NativeOpenXRBinding& binding, FixtureStorage& fixture);
	NativeOpenXRPreparedRenderer(EngineFrameBridge& bridge, const NativeOpenXRBinding& binding);
	static std::unique_ptr<NativeOpenXRBinding> bindIdleGameBridge(EngineFrameBridge& bridge,
		const NativeOpenXRRequirements& requirements);
	bool gameBridgeIdle() const noexcept;
	bool beginDesktopMissionTimeHud(const std::shared_ptr<const FrameUpload::Ticket>& worldTicket);
	std::shared_ptr<const NativeOpenXRDesktopHud> endDesktopMissionTimeHud() noexcept;
	void releaseDesktopMissionTimeHud() noexcept;
	struct MissionFrame {
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		std::optional<EngineFrameBridge::ToneMapping> tone;
	};
	bool missionCaptureAvailable() const noexcept;
	std::optional<MissionFrame> captureMissionFrame();
	std::optional<std::uint64_t> missionBufferRevision(int handle) const noexcept;
	std::shared_ptr<const NativeOpenXRTitlePanel> captureDesktopTitle(UINT logicalBandHeight,
		std::shared_ptr<const NativeOpenXRTitlePanel> cached);
	~NativeOpenXRPreparedRenderer();
	NativeOpenXRPreparedRenderer(const NativeOpenXRPreparedRenderer&) = delete;
	NativeOpenXRPreparedRenderer& operator=(const NativeOpenXRPreparedRenderer&) = delete;

private:
	friend class NativeOpenXRPreparedPacket;
	struct State;
	std::unique_ptr<State> _state;

	std::unique_ptr<PreparedOpenXRGameDraw::EyeBinding> bind(const OpenXREyeSceneDraw::Context& context,
		CompositionTarget* composition, bool linear) const;
	static bool idle(const EngineFrameBridge& bridge) noexcept;
};

// Immutable CPU packet consumed synchronously by both eyes. Model geometry
// metadata and engine handles are borrowed from the game until renderFrame
// returns; native buffers/textures are retained in the recorder's upload slot.
// This first explicit whitelist does not replay the stock simulation, HUD
// gauge updates, or any ordinary screen dispatcher.
class NativeOpenXRPreparedPacket final : public PreparedOpenXRGameDraw {
public:
	struct Primitive {
		material state;
		vertex_layout layout;
		primitive_type topology;
		gr_buffer_handle buffer;
		std::size_t byteOffset = 0;
		int first = 0, count = 0;
		// World primitives carry their model transform. The HUD primitive
		// carries its complete view transform and the packet's HUD projection.
		matrix4 transform;
	};
	// Private mission prop lighting. Optional presence distinguishes a
	// zero-sun ambient forward draw from the existing unlit fixture draws.
	struct DirectionalLighting {
		struct Source {
			vec3d towardSun;
			vec3d rgb;
		};
		static std::optional<DirectionalLighting> capture(const graphics::model_uniform_data& desktop,
			const Source* expectedSuns, std::size_t count) noexcept;
		bool setEyeSpace(graphics::model_uniform_data& constants, const matrix4& eyeView) const noexcept;
	private:
		std::array<vec3d, graphics::MAX_UNIFORM_LIGHTS> _worldDirections{};
		std::size_t _count = 0;
	};
	struct Model {
		model_material state;
		// EngineForwardModels consumes these read-only despite its historical
		// callback signature. Keep metadata alive through renderFrame.
		const indexed_vertex_source* source;
		const vertex_buffer* mesh;
		std::size_t group;
		graphics::model_uniform_data constants;
		std::optional<DirectionalLighting> directionalLighting{};
		std::shared_ptr<const std::vector<matrix4>> batchRows{};
	};
	struct Data {
		vec3d basePosition;
		matrix baseOrientation;
		std::vector<Primitive> worldPrimitives;
		std::vector<Model> worldModels;
		// One already rendered panel, not a request to update HUD twice.
		std::optional<Primitive> retainedHud;
		matrix4 hudProjection;
		std::optional<EngineFrameBridge::ToneMapping> tone;
		std::shared_ptr<const NativeOpenXRTitlePanel> desktopTitle{};
	};

	NativeOpenXRPreparedPacket(NativeOpenXRPreparedRenderer& renderer, Data data)
		: _renderer(renderer), _data(std::move(data)) {}

	void attachDesktopMissionTimeHud(std::shared_ptr<const NativeOpenXRDesktopHud> panel) noexcept
	{
		_desktopHud = std::move(panel);
	}
	NativeOpenXRSession::FrameResult renderFrame(NativeOpenXRStockDraw& stock, NativeOpenXRSession& session,
		XrDuration imageWaitBudget) const noexcept;

private:
	std::unique_ptr<EyeBinding> bindExternalEye(const OpenXREyeSceneDraw::Context&, CompositionTarget*) const override;
	bool drawPreparedWorld(const OpenXREyeSceneDraw::Context&) const override;
	bool drawPreparedHud(const OpenXREyeSceneDraw::Context&, CompositionTarget&) const override;
	void copyDesktopTitle(const OpenXREyeSceneDraw::Context&, CompositionTarget&) const;
	void blendDesktopMissionTimeHud(const OpenXREyeSceneDraw::Context&, CompositionTarget&) const;
	bool recordPrimitive(const Primitive&, const matrix4& view, const matrix4& projection) const;

	NativeOpenXRPreparedRenderer& _renderer;
	const Data _data;
	std::shared_ptr<const NativeOpenXRDesktopHud> _desktopHud;
};

} // namespace graphics::directx12
