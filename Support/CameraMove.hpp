/**
 *  CameraMove.hpp
 *  ONScripter-RU
 *
 *  One axis of a camera quake.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include "External/Compatibility.hpp"
#include "Support/Clock.hpp"

#include <cmath>
#include <cstdint>

class CameraMove {
	double amplitude{0}; //use getter/setter (so that we can make sure cameramoves intelligently initialize/reset themselves after use...)
public:
	enum class Type {
		X,
		Y
	};
	Type moveType;
	Clock clock;
	int multiplier{1};
	unsigned int cycleTime{200}; // ms *half* cycle time
	CameraMove(Type type = Type::X)
	    : moveType(type) {}
	// Nanoseconds: whole milliseconds per frame drop the rest of each frame
	// (3.58 ms becomes 3 at 279 Hz, a 16% slower shake).
	float updateMove(uint64_t advanceNanos) {
		if (getAmplitude() == 0)
			return 0;

		clock.tickNanos(advanceNanos);

		// new non-dampened equation (has no duration)
		const double ms = static_cast<double>(clock.timeNanos()) / 1000000.0;
		return multiplier * getAmplitude() * std::sin(M_PI * ms / static_cast<float>(cycleTime));
	}
	double getAmplitude() {
		return amplitude;
	}
	void setAmplitude(double v) {
		if (v == 0) {
			*this = CameraMove(moveType);
		} else {
			amplitude = v;
		}
	}
};
