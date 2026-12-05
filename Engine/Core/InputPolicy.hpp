/**
 *  InputPolicy.hpp
 *  onscripter-new
 *
 *  Decisions about raw input that do not need SDL, so the tests run on every host.
 *  Event.cpp applies them to keyboard, gamepad and joystick events.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

namespace InputPolicy {

enum class ConfirmKey { Pass, ActNow, Swallow };

// What the event loop does with a key or button event.
// isConfirm: RETURN, KP_ENTER or SPACE. btndownFlag: the script asked for key-down events.
// A confirm key acts on its press, once: its release and its auto-repeats do nothing.
// Nothing is remembered between events, so a press whose release was lost still acts.
constexpr ConfirmKey confirmKey(bool isConfirm, bool down, bool repeat, bool btndownFlag) {
	if (!isConfirm || btndownFlag)
		return ConfirmKey::Pass;
	return down && !repeat ? ConfirmKey::ActNow : ConfirmKey::Swallow;
}

} // namespace InputPolicy
