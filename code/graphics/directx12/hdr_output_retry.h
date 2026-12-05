#pragma once

#include <cstdint>

namespace graphics::directx12 {

// A single timed retry per failed negotiation keeps recoverable display
// races from becoming sticky SDR without repeatedly rebuilding swap chains.
// Units are monotonic milliseconds; unsigned subtraction tolerates wrap.
class HdrOutputRetry {
public:
	static constexpr std::uint64_t delayMs = 750;

	constexpr bool pending() const noexcept { return _state == State::Pending; }

	constexpr void refreshEnvironment() noexcept { _state = State::Idle; }
	constexpr void negotiated() noexcept { _state = State::Idle; }

	constexpr void unavailable(std::uint64_t now) noexcept
	{
		if (_state == State::Idle) {
			_state = State::Pending;
			_failedAt = now;
		}
	}

	constexpr bool consumeIfDue(std::uint64_t now) noexcept
	{
		if (!pending() || now - _failedAt < delayMs) {
			return false;
		}
		_state = State::Spent;
		return true;
	}

private:
	enum class State { Idle, Pending, Spent };
	State _state = State::Idle;
	std::uint64_t _failedAt = 0;
};

} // namespace graphics::directx12
