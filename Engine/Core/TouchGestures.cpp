/**
 *  TouchGestures.cpp
 *  onscripter-new
 *
 *  Touch gesture recogniser for iOS, ported from the Android TouchInput.java.
 *  The states, thresholds and timings are the Android ones.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Engine/Core/TouchGestures.hpp"

#include <algorithm>
#include <cmath>

namespace TouchGestures {

namespace {

constexpr uint64_t LongPressMs          = 400;
constexpr uint64_t TapMs                = 300;
constexpr uint64_t PageRepeatDelayMs    = 450;
constexpr uint64_t PageRepeatIntervalMs = 130;
constexpr float ScrollPxPerTick         = 100;
constexpr float ScrollMinEmitPx         = 3;
constexpr float FlingMinVelocity        = 250; // px/s
constexpr float FlingStopVelocity       = 50;  // px/s
constexpr float FlingFriction           = 0.94f;
constexpr uint64_t FlingFrameMs         = 16;
constexpr uint64_t FlingSampleWindowMs  = 100;
constexpr float CanvasAspect            = 16.0f / 9.0f;
// Backlog scrollbar arrows, as fractions of the letterboxed game area.
constexpr float ArrowXMin = 0.895f, ArrowXMax = 1.000f;
constexpr float ArrowUpYMin = 0.120f, ArrowUpYMax = 0.330f;
constexpr float ArrowDownYMin = 0.670f, ArrowDownYMax = 0.880f;

Action motionAction(float x, float y) {
	return Action{Action::Kind::Motion, x, y};
}

Action clickAction(int fingers, float x, float y) {
	Action action{Action::Kind::Click, x, y};
	action.fingers = fingers;
	return action;
}

Action wheelAction(float ticks) {
	Action action{Action::Kind::Wheel};
	action.wheelTicks = ticks;
	return action;
}

Action keyAction(Key key, bool alt) {
	Action action{Action::Kind::Key};
	action.key = key;
	action.alt = alt;
	return action;
}

} // namespace

Recognizer::Recognizer(float surfaceW, float surfaceH, float touchSlopPx)
    : surfaceW(surfaceW), surfaceH(surfaceH), touchSlop(touchSlopPx), swipeThreshold(touchSlopPx * 6) {}

void Recognizer::setSurface(float w, float h) {
	surfaceW = w;
	surfaceH = h;
}

std::pair<float, float> Recognizer::centroid() const {
	if (fingers.empty())
		return {startX, startY};
	float sx = 0, sy = 0;
	for (const auto &finger : fingers) {
		sx += finger.second.first;
		sy += finger.second.second;
	}
	return {sx / fingers.size(), sy / fingers.size()};
}

int Recognizer::arrowAt(float x, float y) const {
	if (surfaceW <= 0 || surfaceH <= 0)
		return 0;
	// The engine fits the 16:9 canvas inside the surface and letterboxes the rest.
	float canvasW = surfaceW, canvasH = surfaceH;
	if (surfaceW > surfaceH * CanvasAspect)
		canvasW = surfaceH * CanvasAspect;
	else
		canvasH = surfaceW / CanvasAspect;
	const float fx = (x - (surfaceW - canvasW) / 2) / canvasW;
	const float fy = (y - (surfaceH - canvasH) / 2) / canvasH;
	if (fx < ArrowXMin || fx > ArrowXMax)
		return 0;
	if (fy >= ArrowUpYMin && fy <= ArrowUpYMax)
		return 1;
	if (fy >= ArrowDownYMin && fy <= ArrowDownYMax)
		return -1;
	return 0;
}

void Recognizer::fingerDown(uint64_t id, float x, float y, uint64_t ms, int context, std::vector<Action> &out) {
	fingers[id] = {x, y};
	if (fingers.size() == 1)
		beginSingle(x, y, ms, context, out);
	else
		beginMulti(ms);
}

void Recognizer::beginSingle(float x, float y, uint64_t ms, int context, std::vector<Action> &out) {
	longPressAt.reset();
	// Touching the screen stops a glide.
	flingAt.reset();
	flingVelocity = 0;
	state         = State::OnePending;
	startX        = x;
	startY        = y;
	startTime     = ms;
	multiMoved    = false;

	if (context & Backlog) {
		const int arrow = arrowAt(x, y);
		if (arrow != 0) {
			// One page now, then repeat while the finger stays down. Spent, so the
			// release clicks nothing and no long press closes the backlog.
			pageDirection = arrow;
			out.push_back(keyAction(arrow > 0 ? Key::PageUp : Key::PageDown, false));
			pageRepeatAt = ms + PageRepeatDelayMs;
			state        = State::Spent;
			return;
		}
	}

	// Hover first, so the tap lands on whatever is under the finger.
	out.push_back(motionAction(x, y));
	longPressAt = ms + LongPressMs;
}

void Recognizer::beginMulti(uint64_t ms) {
	longPressAt.reset();
	flingAt.reset();
	flingVelocity = 0;
	state         = fingers.size() >= 3 ? State::Three : State::Two;
	const auto c  = centroid();
	startX        = c.first;
	startY        = c.second;
	startTime     = ms;
	lastScrollY   = c.second;
	multiMoved    = false;
	scrollSamples.clear();
	scrollSamples.emplace_back(ms, c.second);
}

void Recognizer::fingerMove(uint64_t id, float x, float y, uint64_t ms, std::vector<Action> &out) {
	auto finger = fingers.find(id);
	if (finger == fingers.end())
		return;
	finger->second = {x, y};

	switch (state) {
		case State::OnePending:
			if (std::hypot(x - startX, y - startY) <= touchSlop)
				return;
			longPressAt.reset();
			state = State::OneDrag;
			out.push_back(motionAction(x, y));
			break;

		case State::OneDrag:
			out.push_back(motionAction(x, y));
			break;

		case State::Two: {
			const float cy = centroid().second;
			scrollSamples.emplace_back(ms, cy);
			while (scrollSamples.front().first + FlingSampleWindowMs < ms)
				scrollSamples.pop_front();
			if (std::fabs(cy - startY) > touchSlop)
				multiMoved = true;
			const float dy = cy - lastScrollY;
			if (std::fabs(dy) >= ScrollMinEmitPx) {
				// Dragging down scrolls the content down: a wheel up, as on every touchscreen.
				out.push_back(wheelAction(dy / ScrollPxPerTick));
				lastScrollY = cy;
			}
			break;
		}

		case State::Three: {
			const auto c = centroid();
			if (std::fabs(c.first - startX) > touchSlop || std::fabs(c.second - startY) > touchSlop)
				multiMoved = true;
			break;
		}

		default:
			break;
	}
}

void Recognizer::fingerUp(uint64_t id, float x, float y, uint64_t ms, int context, std::vector<Action> &out) {
	auto finger = fingers.find(id);
	if (finger == fingers.end())
		return;
	fingers.erase(finger);

	if (!fingers.empty()) {
		resolveMulti(ms, context, out);
		return;
	}

	// The last finger. A fling keeps gliding: unlike TouchInput.java, which
	// stopped it here, so a two-finger fling only lasted while a finger stayed down.
	longPressAt.reset();
	stopPaging();
	if (state == State::OnePending)
		out.push_back(clickAction(1, x, y));
	state = State::Idle;
}

void Recognizer::resolveMulti(uint64_t ms, int context, std::vector<Action> &out) {
	const uint64_t held = ms - startTime;

	if (state == State::Two && !multiMoved && held < TapMs) {
		out.push_back(clickAction(2, startX, startY));
	} else if (state == State::Three && !multiMoved && held < TapMs) {
		// In the backlog a middle click jumps to the line under the fingers.
		if (context & Backlog)
			out.push_back(clickAction(3, startX, startY));
		else
			out.push_back(keyAction(Key::S, true));
	} else if (state == State::Three && multiMoved) {
		const auto c = centroid();
		swipe(c.first - startX, c.second - startY, out);
	} else if (state == State::Two && multiMoved) {
		startFling(ms);
	}

	// One gesture per touch sequence: lifting fingers one at a time must not
	// re-enter Two and fire a second right click.
	if (state != State::Idle)
		state = State::Spent;
}

void Recognizer::startFling(uint64_t ms) {
	while (!scrollSamples.empty() && scrollSamples.front().first + FlingSampleWindowMs < ms)
		scrollSamples.pop_front();
	if (scrollSamples.size() < 2)
		return;
	const auto dt = scrollSamples.back().first - scrollSamples.front().first;
	if (dt == 0)
		return;
	const float velocity = (scrollSamples.back().second - scrollSamples.front().second) * 1000.0f / dt;
	if (std::fabs(velocity) < FlingMinVelocity)
		return;
	flingVelocity = velocity;
	flingAt       = ms + FlingFrameMs;
}

void Recognizer::swipe(float dx, float dy, std::vector<Action> &out) {
	if (std::fabs(dx) < swipeThreshold && std::fabs(dy) < swipeThreshold)
		return;
	// Alt+S and Alt+M are the engine's skip and mute; A is auto mode, Tab the backlog.
	if (std::fabs(dx) > std::fabs(dy))
		out.push_back(dx > 0 ? keyAction(Key::S, true) : keyAction(Key::A, false));
	else
		out.push_back(dy > 0 ? keyAction(Key::Tab, false) : keyAction(Key::M, true));
}

void Recognizer::stopPaging() {
	pageRepeatAt.reset();
	pageDirection = 0;
}

void Recognizer::cancel() {
	longPressAt.reset();
	flingAt.reset();
	flingVelocity = 0;
	stopPaging();
	state = State::Idle;
	fingers.clear();
	scrollSamples.clear();
}

void Recognizer::tick(uint64_t ms, std::vector<Action> &out) {
	if (longPressAt && ms >= *longPressAt) {
		longPressAt.reset();
		if (state == State::OnePending) {
			out.push_back(clickAction(2, startX, startY));
			state = State::Spent;
		}
	}

	if (pageRepeatAt && pageDirection != 0 && ms >= *pageRepeatAt) {
		out.push_back(keyAction(pageDirection > 0 ? Key::PageUp : Key::PageDown, false));
		pageRepeatAt = *pageRepeatAt + PageRepeatIntervalMs;
	}

	while (flingAt && ms >= *flingAt) {
		flingVelocity *= FlingFriction;
		if (std::fabs(flingVelocity) < FlingStopVelocity) {
			flingVelocity = 0;
			flingAt.reset();
			break;
		}
		out.push_back(wheelAction(flingVelocity * FlingFrameMs / 1000.0f / ScrollPxPerTick));
		flingAt = *flingAt + FlingFrameMs;
	}
}

std::optional<uint64_t> Recognizer::nextDeadline() const {
	std::optional<uint64_t> next;
	for (const auto &deadline : {longPressAt, pageRepeatAt, flingAt})
		if (deadline && (!next || *deadline < *next))
			next = deadline;
	return next;
}

} // namespace TouchGestures
