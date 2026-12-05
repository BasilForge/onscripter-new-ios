#include "Engine/Core/InputPolicy.hpp"

#include <cassert>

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
	return 0;
}
