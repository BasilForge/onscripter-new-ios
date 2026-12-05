#include "Support/CameraMove.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace {

void require(bool condition, const char *message) {
	if (!condition) {
		std::cerr << "FAILED: " << message << '\n';
		std::exit(1);
	}
}

// One second at 279 Hz: a frame is 3.584 ms, and whole milliseconds per frame
// would keep only 3 of them, so the shake would run 16% slow.
void tickTests() {
	CameraMove move;
	move.setAmplitude(10);
	const uint64_t frameNanos = 1000000000ULL / 279;
	for (int i = 0; i < 279; ++i)
		move.updateMove(frameNanos);
	require(move.clock.timeNanos() == frameNanos * 279, "a frame's sub-millisecond part reaches the shake clock");
}

// cycleTime is half a cycle: a quarter cycle in, the offset is the amplitude;
// half a cycle in, it is back at zero.
void offsetTests() {
	CameraMove move;
	move.setAmplitude(10);
	move.cycleTime = 200;
	require(std::fabs(move.updateMove(100000000ULL) - 10.0f) < 0.01f, "a quarter cycle in, the offset is the amplitude");
	require(std::fabs(move.updateMove(100000000ULL)) < 0.01f, "half a cycle in, the offset is zero");
}

} // namespace

int main() {
	tickTests();
	offsetTests();
	std::cout << "camera move tests passed\n";
}
