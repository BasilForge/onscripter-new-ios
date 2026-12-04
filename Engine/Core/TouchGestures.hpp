/**
 *  TouchGestures.hpp
 *  onscripter-new
 *
 *  Touch gesture recogniser for iOS, ported from the Android TouchInput.java:
 *  taps, long press, two-finger right click and scrolling with a fling,
 *  three-finger tap and swipes, and the backlog scrollbar arrows.
 *  It only turns finger events into actions; Event.cpp turns the actions into
 *  SDL events. No SDL here, so the tests run on every host.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace TouchGestures {

enum class Key { S, A, Tab, M, PageUp, PageDown };

// Same bits as ONScripter::InputContextNovel / Backlog / Paged.
enum Context : int { Novel = 1 << 0, Backlog = 1 << 1, Paged = 1 << 2 };

struct Action {
	enum class Kind { Motion, Click, Wheel, Key } kind;
	float x{0}, y{0};    // surface pixels (Motion, Click)
	int fingers{0};      // Click: 1 left, 2 right, 3 middle
	float wheelTicks{0}; // Wheel: positive = wheel up (fingers dragged down)
	Key key{Key::S};
	bool alt{false};
	bool operator==(const Action &) const = default;
};

class Recognizer {
public:
	Recognizer(float surfaceW, float surfaceH, float touchSlopPx); // swipe threshold = 6 * touchSlopPx
	void setSurface(float w, float h);
	void fingerDown(uint64_t id, float x, float y, uint64_t ms, int context, std::vector<Action> &out);
	void fingerMove(uint64_t id, float x, float y, uint64_t ms, std::vector<Action> &out);
	void fingerUp(uint64_t id, float x, float y, uint64_t ms, int context, std::vector<Action> &out);
	void cancel();
	void tick(uint64_t ms, std::vector<Action> &out); // long press, page repeat, fling
	std::optional<uint64_t> nextDeadline() const;

private:
	enum class State { Idle, OnePending, OneDrag, Two, Three, Spent };

	std::pair<float, float> centroid() const;
	int arrowAt(float x, float y) const;
	void beginSingle(float x, float y, uint64_t ms, int context, std::vector<Action> &out);
	void beginMulti(uint64_t ms);
	void resolveMulti(uint64_t ms, int context, std::vector<Action> &out);
	void startFling(uint64_t ms);
	void swipe(float dx, float dy, std::vector<Action> &out);
	void stopPaging();

	float surfaceW, surfaceH, touchSlop, swipeThreshold;
	State state{State::Idle};
	std::map<uint64_t, std::pair<float, float>> fingers;
	float startX{0}, startY{0}, lastScrollY{0};
	uint64_t startTime{0};
	bool multiMoved{false};
	std::deque<std::pair<uint64_t, float>> scrollSamples; // (ms, centroid y) for the fling speed
	std::optional<uint64_t> longPressAt, pageRepeatAt, flingAt;
	int pageDirection{0};
	float flingVelocity{0}; // px/s, positive = downward
};

} // namespace TouchGestures
