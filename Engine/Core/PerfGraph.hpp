#pragma once

// The developer counter's frame-time graph as one triangle batch: one rectangle per frame
// (4 vertices, 6 indices), drawn with a white texel and the bar colour on its corners.
// One batch instead of a draw per bar: 150 separate draws made the GPU queue wait several
// times inside the frame that rebuilt the counter, so the counter showed its own hitches.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace PerfGraph {

struct Color {
	float r, g, b, a;
};

// Green up to 5% over the frame budget, yellow up to one and a half frames, red past that.
constexpr Color barColor(double ms, double targetMs) {
	if (ms > targetMs * 1.5)
		return {230 / 255.0f, 80 / 255.0f, 70 / 255.0f, 235 / 255.0f};
	if (ms > targetMs * 1.05)
		return {235 / 255.0f, 200 / 255.0f, 60 / 255.0f, 235 / 255.0f};
	return {80 / 255.0f, 220 / 255.0f, 110 / 255.0f, 235 / 255.0f};
}

// Appends a bar for each of the count oldest-first samples (sample(i) is in ms) that is above
// zero, in a graph slots bars wide at (x, y) of width x height. Full scale is twice the target,
// so the midline is the frame budget and taller frames are clipped.
// Whether the counter's rect is composed again this frame (refreshRequired: it was just turned on or off).
// Only while it is being taken down: up, it is opaque and covers its rect. The main loop does this even when
// something else was composed that frame, because the toggle comes after that composite.
constexpr bool recomposeRect(bool refreshRequired, bool visible) {
	return refreshRequired && !visible;
}

template <typename Vertex, typename Sample>
void appendBars(std::vector<Vertex> &vertices, std::vector<uint16_t> &indices, size_t count, size_t slots, Sample sample,
                double targetMs, float x, float y, float width, float height) {
	const double fullScaleMs = targetMs * 2.0;
	const float barWidth     = width / static_cast<float>(slots);
	const float bottom       = y + height;
	for (size_t i = 0; i < count; ++i) {
		const double ms = sample(i);
		if (ms <= 0.0)
			continue;
		const float top   = bottom - static_cast<float>(std::min(1.0, ms / fullScaleMs) * height);
		const float left  = x + static_cast<float>(i) * barWidth;
		const float right = left + barWidth;
		const Color c     = barColor(ms, targetMs);
		const auto base   = static_cast<uint16_t>(vertices.size());
		for (const float vy : {top, bottom})
			for (const float vx : {left, right})
				vertices.push_back(Vertex{vx, vy, c.r, c.g, c.b, c.a, 0.5f, 0.5f});
		for (const int corner : {0, 1, 2, 2, 1, 3})
			indices.push_back(static_cast<uint16_t>(base + corner));
	}
}

} // namespace PerfGraph
