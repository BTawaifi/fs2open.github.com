#pragma once

#include "device.h"

#include <array>
#include <cstddef>

namespace graphics::directx12 {

// The engine's scopes are logical, not command-list-local: a scope can wrap
// frame acquisition, skipped drawables or presentation. Mirror open scopes
// on each list and close that list's events before submit or discard.
class EngineDebugGroups {
public:
	void push(const char* name) noexcept
	{
		if (_depth >= _labels.size()) {
			++_depth;
			return;
		}
		auto& label = _labels[_depth++];
		const auto length = name && *name
			? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, label.text.data(),
				static_cast<int>(label.text.size()))
			: 0;
		label.bytes = length > 0 ? static_cast<UINT>(length * sizeof(wchar_t)) : 0;
		if (_list) {
			emit(label);
		}
	}

	void pop() noexcept
	{
		if (_depth && --_depth < _labels.size() && _list) {
			_list->EndEvent();
		}
	}

	void startList(ID3D12GraphicsCommandList* list) noexcept
	{
		_list = list;
		for (std::size_t i = 0; i < _depth && i < _labels.size(); ++i) {
			emit(_labels[i]);
		}
	}

	void finishList() noexcept
	{
		if (_list) {
			for (std::size_t i = 0; i < _depth && i < _labels.size(); ++i) {
				_list->EndEvent();
			}
			_list = nullptr;
		}
	}

private:
	struct Label {
		std::array<wchar_t, 128> text;
		UINT bytes;
	};
	void emit(const Label& label) noexcept
	{
		// Legacy PIX Unicode metadata (WINPIX_EVENT_UNICODE_VERSION in
		// Microsoft's pix3_win.h), also consumed by RenderDoc. No optional
		// runtime DLL or binary PIX3 event format is needed for these labels.
		constexpr UINT UnicodeEvent = 0;
		constexpr wchar_t Fallback[] = L"FreeSpace render group";
		if (label.bytes) {
			_list->BeginEvent(UnicodeEvent, label.text.data(), label.bytes);
		} else {
			_list->BeginEvent(UnicodeEvent, Fallback, sizeof(Fallback));
		}
	}

	std::array<Label, 32> _labels;
	std::size_t _depth = 0;
	ID3D12GraphicsCommandList* _list = nullptr;
};

} // namespace graphics::directx12
