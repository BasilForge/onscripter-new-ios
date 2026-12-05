/**
 *  Camera.hpp
 *  ONScripter-RU
 *
 *  Camera view interface for object movement.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include "External/Compatibility.hpp"
#include "Support/CameraMove.hpp"

#include "Engine/Graphics/RendererBackend.hpp"

#include <cmath>

class Camera {
public:
	float2 pos{0, 0};
	float2 offset_pos{0, 0};
	RenderRect center_pos{0, 0, 0, 0};
	bool has_moved{false};
	CameraMove x_move{CameraMove::Type::X}, y_move{CameraMove::Type::X};
	bool isMoving() {
		return x_move.getAmplitude() || y_move.getAmplitude();
	}
	void update(uint64_t advanceNanos) {
		auto newPos{offset_pos};
		newPos.x += x_move.updateMove(advanceNanos);
		newPos.y += y_move.updateMove(advanceNanos);

		if (pos.x != newPos.x || pos.y != newPos.y) {
			has_moved = true;
			pos       = newPos;
		}
	}
	void resetMove() {
		x_move.setAmplitude(0);
		y_move.setAmplitude(0);
		pos.x = 0;
		pos.y = 0;
	}
};
