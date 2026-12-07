#include "Engine/Core/PerfGraph.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace {
struct Vertex { // the layout of GPU_TriangleBatchVertex
	float x, y, r, g, b, a, s, t;
};
} // namespace

int main() {
	using PerfGraph::barColor;
	// Green up to 5% over the target, yellow up to one and a half frames, red past that.
	assert(barColor(10.4, 10.0).g > barColor(10.4, 10.0).r);
	const auto yellow = barColor(10.6, 10.0);
	assert(yellow.r > 0.9f && yellow.g > 0.7f && yellow.b < 0.3f);
	assert(barColor(15.0, 10.0).g == yellow.g);
	const auto red = barColor(15.1, 10.0);
	assert(red.r > red.g && red.r > red.b);

	// Four slots 100 px wide from (12, 38), 40 px tall; full scale is twice the 10 ms target.
	const double samples[] = {5.0, 0.0, 15.0, 40.0};
	std::vector<Vertex> vertices;
	std::vector<uint16_t> indices;
	PerfGraph::appendBars(vertices, indices, 4, 4, [&](size_t i) { return samples[i]; }, 10.0, 12.0f, 38.0f, 400.0f, 40.0f);
	assert(vertices.size() == 12 && indices.size() == 18); // the empty sample draws no bar

	// 5 ms is a quarter of full scale: 10 px up from the bottom (78), in slot 0.
	assert(vertices[0].x == 12.0f && vertices[0].y == 68.0f);
	assert(vertices[3].x == 112.0f && vertices[3].y == 78.0f);
	// 15 ms sits in slot 2, three quarters up.
	assert(vertices[4].x == 212.0f && vertices[4].y == 48.0f);
	// 40 ms is clipped to the full height, in slot 3.
	assert(vertices[8].x == 312.0f && vertices[8].y == 38.0f && vertices[11].x == 412.0f);
	assert(vertices[0].g > vertices[0].r && vertices[4].r == yellow.r && vertices[8].r == red.r);
	// Each bar has its colour on all four corners and samples the middle of the white texel.
	for (size_t i = 0; i < vertices.size(); ++i) {
		assert(vertices[i].r == vertices[i - i % 4].r && vertices[i].a == vertices[i - i % 4].a);
		assert(vertices[i].s == 0.5f && vertices[i].t == 0.5f);
	}
	// Two triangles per bar, over that bar's own corners.
	const uint16_t expected[] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7, 8, 9, 10, 10, 9, 11};
	for (size_t i = 0; i < 18; ++i)
		assert(indices[i] == expected[i]);

	// Appending keeps what is there: the next bar's indices start after the existing vertices.
	PerfGraph::appendBars(vertices, indices, 1, 4, [](size_t) { return 5.0; }, 10.0, 0.0f, 0.0f, 400.0f, 40.0f);
	assert(vertices.size() == 16 && indices.size() == 24 && indices[18] == 12);

	// The counter's rect is composed again while the counter is being taken down, and only then:
	// turned on or up, the opaque panel covers it.
	assert(PerfGraph::recomposeRect(true, false));
	assert(!PerfGraph::recomposeRect(true, true));
	assert(!PerfGraph::recomposeRect(false, true));
	assert(!PerfGraph::recomposeRect(false, false));
	return 0;
}
