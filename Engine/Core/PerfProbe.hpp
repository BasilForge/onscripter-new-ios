#pragma once

// What the developer counter measures besides frame times: which threads use the CPU, and what the main
// thread spent in the last long frame. Both answer questions the phone cannot answer otherwise: there is no
// profiler there, only the counter.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace PerfProbe {

// Main-thread work that can hold a frame: waiting for a sound to be decoded, building a GPU pipeline the
// first time it is drawn with, and building an image (decode, conversion, alpha).
enum Cost : size_t { Sound, Pipeline, Image, CostCount };

inline std::atomic<std::thread::id> watchedThread{};
inline std::array<uint64_t, CostCount> frameCostNanos{}; // touched by the watched thread only

// Costs are counted from now on, on the calling thread (the main loop's) only: work on other threads does not
// hold a frame.
inline void watchThisThread() {
	watchedThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
}

inline bool onWatchedThread() {
	return watchedThread.load(std::memory_order_relaxed) == std::this_thread::get_id();
}

inline void add(Cost cost, uint64_t nanos) {
	if (onWatchedThread())
		frameCostNanos[cost] += nanos;
}

// Times its scope into add(). Reads no clock off the watched thread, so it costs nothing while the counter is off.
class Scope {
public:
	explicit Scope(Cost cost)
	    : cost(cost), watched(onWatchedThread()) {
		if (watched)
			start = std::chrono::steady_clock::now();
	}
	~Scope() {
		if (watched)
			frameCostNanos[cost] += static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
	}
	Scope(const Scope &) = delete;
	Scope &operator=(const Scope &) = delete;

private:
	Cost cost;
	bool watched;
	std::chrono::steady_clock::time_point start{};
};

struct LongFrame {
	double frameMs{0.0}; // 0 until there has been one
	std::array<double, CostCount> costMs{};
};

// Ends a frame. One over 1.5x the target (the graph's red bars) becomes `last`, with the costs counted during it;
// the costs start again from zero either way. True when it was long.
inline bool takeFrame(double frameMs, double targetMs, LongFrame &last) {
	const bool isLong = frameMs > targetMs * 1.5;
	if (isLong) {
		last.frameMs = frameMs;
		for (size_t i = 0; i < CostCount; ++i)
			last.costMs[i] = static_cast<double>(frameCostNanos[i]) / 1e6;
	}
	frameCostNanos.fill(0);
	return isLong;
}

inline std::string formatLongFrame(const LongFrame &last) {
	if (last.frameMs <= 0.0)
		return "LONG none";
	char buffer[96];
	std::snprintf(buffer, sizeof(buffer), "LONG %.1f ms  snd %.1f  pipe %.1f  img %.1f", last.frameMs,
	              last.costMs[Sound], last.costMs[Pipeline], last.costMs[Image]);
	return buffer;
}

struct ThreadSample {
	uint64_t id; // unique for the life of the process
	uint64_t cpuNanos;
	std::string name;
	bool self; // the thread taking the sample
};

struct ThreadShare {
	std::string name;
	double percent; // of one core
};

// Short enough for two to a row of the panel: Apple's "com.apple." dropped, 13 characters at most, and "?" for
// the unnamed (dispatch workers), which then count together.
inline std::string shortThreadName(const std::string &name) {
	if (name.empty())
		return "?";
	const std::string applePrefix = "com.apple.";
	const size_t from             = name.rfind(applePrefix, 0) == 0 ? applePrefix.size() : 0;
	return name.substr(from, 13);
}

// CPU per thread name since the previous update, busiest first, the sampling thread left out (the panel's
// loop figure is that one). A thread first seen now counts in full: it started after the previous update. The
// first update only records.
class ThreadTracker {
public:
	std::vector<ThreadShare> update(const std::vector<ThreadSample> &samples, uint64_t elapsedNanos) {
		std::unordered_map<uint64_t, uint64_t> seen;
		std::map<std::string, uint64_t> byName;
		for (const auto &sample : samples) {
			seen[sample.id] = sample.cpuNanos;
			if (!primed || sample.self)
				continue;
			const auto previous = last.find(sample.id);
			const uint64_t from = previous != last.end() ? previous->second : 0;
			if (sample.cpuNanos > from)
				byName[shortThreadName(sample.name)] += sample.cpuNanos - from;
		}
		last.swap(seen);

		std::vector<ThreadShare> shares;
		if (primed && elapsedNanos > 0)
			for (const auto &[name, nanos] : byName)
				shares.push_back({name, static_cast<double>(nanos) * 100.0 / static_cast<double>(elapsedNanos)});
		primed = true;
		std::stable_sort(shares.begin(), shares.end(),
		                 [](const ThreadShare &a, const ThreadShare &b) { return a.percent > b.percent; });
		return shares;
	}

private:
	std::unordered_map<uint64_t, uint64_t> last;
	bool primed{false};
};

// One panel row: two threads from `first`, "THR -" when no other thread used the CPU, empty past the end.
inline std::string formatThreadRow(const std::vector<ThreadShare> &shares, size_t first) {
	if (shares.empty())
		return first == 0 ? "THR -" : "";
	if (first >= shares.size())
		return "";
	std::string row = "THR";
	for (size_t i = first; i < std::min(shares.size(), first + 2); ++i) {
		char entry[48];
		std::snprintf(entry, sizeof(entry), "%s%s %.0f%%", i == first ? " " : "   ", shares[i].name.c_str(), shares[i].percent);
		row += entry;
	}
	return row;
}

} // namespace PerfProbe
