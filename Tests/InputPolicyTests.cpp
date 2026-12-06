#include "Engine/Core/InputPolicy.hpp"

#include <cassert>
#include <cstdint>
#include <initializer_list>

int main() {
	using InputPolicy::ConfirmKey;
	using InputPolicy::confirmKey;
	assert(confirmKey(true, true, false, false) == ConfirmKey::ActNow);   // the press acts
	assert(confirmKey(true, false, false, false) == ConfirmKey::Swallow); // its release does nothing
	assert(confirmKey(true, true, true, false) == ConfirmKey::Swallow);   // auto-repeat does nothing
	assert(confirmKey(true, true, false, true) == ConfirmKey::Pass);      // btndown scripts keep both
	assert(confirmKey(true, false, false, true) == ConfirmKey::Pass);
	assert(confirmKey(false, true, false, false) == ConfirmKey::Pass); // other keys untouched
	assert(confirmKey(false, false, false, false) == ConfirmKey::Pass);

	// A finger held since 1000 ms is due once strictly older than the 80 ms span: at 1081.
	using InputPolicy::fingerFlushInMs;
	static_assert(fingerFlushInMs(1000, 1000, 80) == 81);
	static_assert(fingerFlushInMs(1000, 1080, 80) == 1);
	static_assert(fingerFlushInMs(1000, 1081, 80) == 0);
	static_assert(fingerFlushInMs(1000, 5000, 80) == 0);
	static_assert(fingerFlushInMs(0xFFFFFFF0u, 0x10u, 80) == 49); // SDL's millisecond ticks wrap
	for (const uint32_t held : {1000u, 0xFFFFFFF0u})
		for (uint32_t age = 0; age <= 200; ++age)
			assert((fingerFlushInMs(held, held + age, 80) == 0) == (age > 80)); // due exactly when older than the span
	return 0;
}
