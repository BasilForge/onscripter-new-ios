#include "Engine/Core/PerfProbe.hpp"

#include <cassert>
#include <chrono>
#include <thread>
#include <vector>

int main() {
	using namespace PerfProbe;

	// Thread names: Apple's prefix dropped, cut to 13 characters, unnamed threads share "?".
	assert(shortThreadName("com.apple.audio.IOThread.client") == "audio.IOThrea");
	assert(shortThreadName("SDLAudioP1") == "SDLAudioP1");
	assert(shortThreadName("") == "?");

	ThreadTracker tracker;
	// The first sample only records.
	assert(tracker.update({{1, 50'000'000, "main", true}, {2, 10'000'000, "SDLAudioP1", false}, {3, 0, "eventQueueQueue", false}},
	                      0)
	           .empty());
	// 500 ms later: audio used 60 ms, the event worker 5 ms, two unnamed threads 25 ms between them (one of them
	// new, so all of its time counts). The calling thread is left out: the panel's loop figure is that one.
	auto shares = tracker.update({{1, 400'000'000, "main", true},
	                              {2, 70'000'000, "SDLAudioP1", false},
	                              {3, 5'000'000, "eventQueueQueue", false},
	                              {4, 20'000'000, "", false},
	                              {5, 5'000'000, "", false}},
	                             500'000'000);
	assert(shares.size() == 3);
	assert(shares[0].name == "SDLAudioP1" && shares[0].percent == 12.0);
	assert(shares[1].name == "?" && shares[1].percent == 5.0);
	assert(shares[2].name == "eventQueueQue" && shares[2].percent == 1.0);
	// Two threads to a row, busiest first.
	assert(formatThreadRow(shares, 0) == "THR SDLAudioP1 12%   ? 5%");
	assert(formatThreadRow(shares, 2) == "THR eventQueueQue 1%");
	assert(formatThreadRow(shares, 4).empty());
	assert(formatThreadRow({}, 0) == "THR -");
	// Threads that ended are forgotten, and a count that went backwards counts nothing.
	shares = tracker.update({{1, 500'000'000, "main", true}, {2, 60'000'000, "SDLAudioP1", false}}, 500'000'000);
	assert(shares.empty());
	shares = tracker.update({{2, 65'000'000, "SDLAudioP1", false}, {3, 1'000'000, "eventQueueQueue", false}}, 500'000'000);
	assert(shares.size() == 2 && shares[0].percent == 1.0 && shares[1].name == "eventQueueQue" && shares[1].percent == 0.2);

	// The last long frame and what the main thread spent in it.
	LongFrame last;
	assert(formatLongFrame(last) == "LONG none");
	add(Sound, 5'000'000); // before any thread is watched: ignored
	watchThisThread();
	assert(takeFrame(30.0, 10.0, last) && last.costMs[Sound] == 0.0);
	add(Sound, 16'800'000);
	add(Pipeline, 200'000);
	std::thread other([] { add(Image, 50'000'000); }); // another thread's work does not hold the frame
	other.join();
	assert(takeFrame(25.3, 8.3, last));
	assert(last.frameMs == 25.3 && last.costMs[Sound] == 16.8 && last.costMs[Pipeline] == 0.2 && last.costMs[Image] == 0.0);
	assert(formatLongFrame(last) == "LONG 25.3 ms  snd 16.8  pipe 0.2  img 0.0");
	// A frame on time keeps the last long one; each frame starts again from zero. Long means above 1.5x the
	// target, as the graph's red bars do.
	add(Image, 3'000'000);
	assert(!takeFrame(15.0, 10.0, last) && last.frameMs == 25.3);
	assert(takeFrame(15.1, 10.0, last) && last.frameMs == 15.1 && last.costMs[Image] == 0.0);
	// A scope times itself into the frame.
	{
		Scope probe(Image);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	assert(takeFrame(30.0, 10.0, last) && last.costMs[Image] >= 2.0);

	return 0;
}
