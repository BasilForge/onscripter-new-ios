/**
 *  InputPolicy.hpp
 *  onscripter-new
 *
 *  Decisions about raw input that do not need SDL, so the tests run on every host.
 *  Event.cpp applies them to keyboard, gamepad, joystick and finger events.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include <cstdint>

namespace InputPolicy {

enum class ConfirmKey { Pass, ActNow, Swallow };

// What the event loop does with a key or button event.
// actsOnPress: a confirm key (RETURN, KP_ENTER, SPACE) or one that moves the highlight or turns a page.
// btndownFlag: the script asked for key-down events.
// Such a key acts on its press, once: its release and its auto-repeats do nothing.
// Nothing is remembered between events, so a press whose release was lost still acts.
constexpr ConfirmKey confirmKey(bool actsOnPress, bool down, bool repeat, bool btndownFlag) {
	if (!actsOnPress || btndownFlag)
		return ConfirmKey::Pass;
	return down && !repeat ? ConfirmKey::ActNow : ConfirmKey::Swallow;
}

// Milliseconds until a finger event held since heldMs is due, by SDL's millisecond ticks: due once it is
// strictly older than spanMs (fetchEventsToQueue then passes it on). 0 once due. The difference wraps with the ticks.
constexpr uint32_t fingerFlushInMs(uint32_t heldMs, uint32_t nowMs, uint32_t spanMs) {
	const int32_t dueIn = static_cast<int32_t>(heldMs + spanMs + 1 - nowMs);
	return dueIn > 0 ? static_cast<uint32_t>(dueIn) : 0;
}

} // namespace InputPolicy
