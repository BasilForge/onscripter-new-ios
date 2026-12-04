#include "Engine/Core/TouchGestures.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace TouchGestures;

namespace {

void require(bool condition, const char *message) {
	if (!condition) {
		std::cerr << "FAILED: " << message << '\n';
		std::exit(1);
	}
}

constexpr float W = 2796, H = 1290, Slop = 24;

Action motion(float x, float y) {
	return Action{Action::Kind::Motion, x, y};
}
Action click(int fingers, float x, float y) {
	Action a{Action::Kind::Click, x, y};
	a.fingers = fingers;
	return a;
}
Action key(Key k, bool alt = false) {
	Action a{Action::Kind::Key};
	a.key = k;
	a.alt = alt;
	return a;
}

using Actions = std::vector<Action>;

void tapTests() {
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerUp(1, 500, 600, 100, Novel, out);
		require(out == Actions{motion(500, 600), click(1, 500, 600)}, "tap is a left click");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerMove(1, 510, 600, 20, out);
		r.fingerUp(1, 510, 600, 100, Novel, out);
		require(out == Actions{motion(500, 600), click(1, 510, 600)}, "movement inside the slop is still a tap");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerMove(1, 560, 600, 20, out);
		r.fingerUp(1, 560, 600, 100, Novel, out);
		require(out == Actions{motion(500, 600), motion(560, 600)}, "a drag moves the cursor and does not click");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 100, 600, 0, Novel, out);
		r.fingerUp(1, 100, 600, 100, Novel, out);
		require(out == Actions{motion(100, 600), click(1, 100, 600)}, "a tap in the pillarbox bar still clicks");
	}
}

void longPressTests() {
	Recognizer r(W, H, Slop);
	Actions out;
	r.fingerDown(1, 500, 600, 0, Novel, out);
	require(r.nextDeadline() == 400u, "long press deadline");
	out.clear();
	r.tick(399, out);
	require(out.empty(), "nothing before 400 ms");
	r.tick(400, out);
	require(out == Actions{click(2, 500, 600)}, "long press is a right click");
	out.clear();
	r.fingerUp(1, 500, 600, 450, Novel, out);
	require(out.empty(), "lifting after a long press does nothing");
}

void twoFingerTests() {
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerDown(2, 700, 600, 10, Novel, out);
		r.fingerUp(2, 700, 600, 100, Novel, out);
		r.fingerUp(1, 500, 600, 150, Novel, out);
		require(out == Actions{motion(500, 600), click(2, 600, 600)}, "two-finger tap is one right click, fingers lifted one at a time");
		out.clear();
		r.tick(1000, out);
		require(out.empty(), "the cancelled long press never fires");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerDown(2, 700, 600, 10, Novel, out);
		r.fingerUp(2, 700, 600, 310, Novel, out);
		r.fingerUp(1, 500, 600, 320, Novel, out);
		require(out == Actions{motion(500, 600)}, "a 300 ms two-finger hold is not a tap");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerDown(2, 700, 600, 0, Novel, out);
		out.clear();
		uint64_t t = 0;
		for (int step = 1; step <= 10; step++) {
			t += 100;
			r.fingerMove(1, 500, 600 + 6.0f * step, t, out);
			r.fingerMove(2, 700, 600 + 6.0f * step, t, out);
		}
		r.fingerUp(2, 700, 660, t + 10, Novel, out);
		r.fingerUp(1, 500, 660, t + 20, Novel, out);
		float ticks = 0;
		bool allWheel = true, allPositive = true;
		for (const auto &a : out) {
			allWheel    = allWheel && a.kind == Action::Kind::Wheel;
			allPositive = allPositive && a.wheelTicks > 0;
			ticks += a.wheelTicks;
		}
		require(allWheel && !out.empty(), "a slow two-finger drag only scrolls");
		require(allPositive, "dragging down is wheel up");
		require(std::fabs(ticks - 0.6f) < 0.001f, "scroll distance follows the fingers (60 px = 0.6 ticks)");
		require(!r.nextDeadline(), "a slow drag does not fling");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 500, 600, 0, Novel, out);
		r.fingerDown(2, 700, 600, 0, Novel, out);
		for (int step = 1; step <= 10; step++) {
			r.fingerMove(1, 500, 600 + 10.0f * step, step * 10, out);
			r.fingerMove(2, 700, 600 + 10.0f * step, step * 10, out);
		}
		r.fingerUp(2, 700, 700, 100, Novel, out);
		r.fingerUp(1, 500, 700, 101, Novel, out);
		out.clear();
		require(r.nextDeadline().has_value(), "a fast two-finger drag flings");
		float previous = 1e9f;
		bool shrinking = true;
		for (uint64_t t = 116; r.nextDeadline() && t < 5000; t += 16)
			r.tick(t, out);
		for (const auto &a : out) {
			shrinking = shrinking && a.kind == Action::Kind::Wheel && a.wheelTicks > 0 && a.wheelTicks < previous;
			previous  = a.wheelTicks;
		}
		require(out.size() > 10 && shrinking, "the fling glides with decreasing wheel ticks");
		require(!r.nextDeadline(), "the fling stops");
	}
}

void threeFingerTests() {
	for (int context : {int(Novel), int(Backlog)}) {
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, 400, 600, 0, context, out);
		r.fingerDown(2, 500, 600, 0, context, out);
		r.fingerDown(3, 600, 600, 0, context, out);
		out.clear();
		r.fingerUp(3, 600, 600, 200, context, out);
		r.fingerUp(2, 500, 600, 210, context, out);
		r.fingerUp(1, 400, 600, 220, context, out);
		if (context == Novel)
			require(out == Actions{key(Key::S, true)}, "three-finger tap skips");
		else
			require(out == Actions{click(3, 500, 600)}, "three-finger tap in the backlog is a middle click");
	}

	struct Swipe {
		float dx, dy;
		Actions want;
		const char *message;
	};
	const Swipe swipes[] = {
	    {200, 0, {key(Key::S, true)}, "swipe right skips"},
	    {-200, 0, {key(Key::A)}, "swipe left is auto mode"},
	    {0, 200, {key(Key::Tab)}, "swipe down opens the backlog"},
	    {0, -200, {key(Key::M, true)}, "swipe up mutes"},
	    {100, 0, {}, "a short swipe does nothing"},
	};
	for (const auto &s : swipes) {
		Recognizer r(W, H, Slop);
		Actions out;
		const float xs[] = {1300, 1400, 1500};
		for (int i = 0; i < 3; i++)
			r.fingerDown(i + 1, xs[i], 600, 0, Novel, out);
		out.clear();
		for (int i = 0; i < 3; i++)
			r.fingerMove(i + 1, xs[i] + s.dx, 600 + s.dy, 50, out);
		r.fingerUp(3, xs[2] + s.dx, 600 + s.dy, 300, Novel, out);
		r.fingerUp(2, xs[1] + s.dx, 600 + s.dy, 310, Novel, out);
		r.fingerUp(1, xs[0] + s.dx, 600 + s.dy, 320, Novel, out);
		require(out == s.want, s.message);
	}
}

void backlogArrowTests() {
	const float canvasW = H * 16.0f / 9.0f;
	const float x       = (W - canvasW) / 2.0f + 0.95f * canvasW;
	const float y       = 0.2f * H;
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, x, y, 0, Backlog, out);
		require(out == Actions{key(Key::PageUp)}, "the up arrow pages up at once");
		require(r.nextDeadline() == 450u, "repeat after 450 ms");
		r.tick(450, out);
		r.tick(580, out);
		require(out == Actions{key(Key::PageUp), key(Key::PageUp), key(Key::PageUp)}, "held arrow repeats every 130 ms");
		out.clear();
		r.fingerUp(1, x, y, 600, Backlog, out);
		require(out.empty() && !r.nextDeadline(), "lifting stops paging without a click");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, x, 0.75f * H, 0, Backlog, out);
		require(out == Actions{key(Key::PageDown)}, "the down arrow pages down");
	}
	{
		Recognizer r(W, H, Slop);
		Actions out;
		r.fingerDown(1, x, y, 0, Novel, out);
		r.fingerUp(1, x, y, 100, Novel, out);
		require(out == Actions{motion(x, y), click(1, x, y)}, "outside the backlog the arrow area is a normal tap");
	}
}

} // namespace

int main() {
	tapTests();
	longPressTests();
	twoFingerTests();
	threeFingerTests();
	backlogArrowTests();
	return 0;
}
