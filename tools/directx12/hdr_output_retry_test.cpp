// Portable test of the recovery budget; actual DXGI is tested separately.
#include "graphics/directx12/hdr_output_retry.h"

#include <limits>

namespace dx = graphics::directx12;

constexpr bool test()
{
	dx::HdrOutputRetry retry;
	if (retry.pending() || retry.consumeIfDue(9000)) {
		return false; // Ordinary SDR never pays for a retry.
	}
	retry.unavailable(100);
	retry.unavailable(500); // Additional failure reports must not defer the retry.
	if (!retry.pending() || retry.consumeIfDue(849) || !retry.consumeIfDue(850)) {
		return false;
	}
	retry.unavailable(850); // The same monitor rejected the retry.
	if (retry.pending() || retry.consumeIfDue(10000)) {
		return false; // No repeated swap-chain rebuild loop.
	}
	retry.refreshEnvironment(); // A monitor or factory changed.
	retry.unavailable(10000);
	if (!retry.consumeIfDue(10750)) {
		return false;
	}
	retry.negotiated();
	retry.unavailable(10800); // A later, independent negotiation may fail.
	if (!retry.consumeIfDue(11550)) {
		return false;
	}
	retry.refreshEnvironment();
	retry.unavailable(std::numeric_limits<std::uint64_t>::max() - 5);
	return !retry.consumeIfDue(743) && retry.consumeIfDue(744);
}

static_assert(test());
int main() {}
