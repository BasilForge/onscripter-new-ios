#include "Support/WorkScheduler.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

constexpr uint64_t ms = WorkSchedule::Millisecond;

uint64_t since(uint64_t start) {
	return WorkSchedule::now() - start;
}

} // namespace

int main() {
	WorkSignal signal;

	// A notify after the snapshot ends the wait at once, with true.
	uint64_t observed = signal.snapshot();
	signal.notify();
	assert(signal.waitUntil(observed, WorkSchedule::now() + 2000 * ms));

	// With nothing to wake it, the wait runs to its deadline and reports false.
	observed       = signal.snapshot();
	uint64_t start = WorkSchedule::now();
	assert(!signal.waitUntil(observed, start + 20 * ms));
	assert(since(start) >= 19 * ms);

	// A notify from another thread ends a wait that also watches input, with true.
	observed = signal.snapshot();
	start    = WorkSchedule::now();
	std::thread notifier([&signal] {
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		signal.notify();
	});
	assert(signal.waitUntil(observed, start + 2000 * ms, true));
	assert(since(start) < 1000 * ms);
	notifier.join();

#ifdef _WIN32
	assert(signal.inputWakes());
	MSG msg;
	PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // gives this thread its message queue

	// A message posted to the waiting thread ends a wait that watches input, with false: the caller pumps it.
	observed         = signal.snapshot();
	start            = WorkSchedule::now();
	const DWORD self = GetCurrentThreadId();
	std::thread poster([self] {
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		PostThreadMessageW(self, WM_APP, 0, 0);
	});
	assert(!signal.waitUntil(observed, start + 2000 * ms, true));
	assert(since(start) < 1000 * ms);
	poster.join();

	// A wait that does not watch input sleeps on with the message queued (the event worker's wait).
	start = WorkSchedule::now();
	assert(!signal.waitUntil(observed, start + 50 * ms));
	assert(since(start) >= 49 * ms);

	// Input left in the queue, even once looked at, ends the wait at once: a pump that stopped early left it there.
	assert(PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE));
	start = WorkSchedule::now();
	assert(!signal.waitUntil(observed, start + 2000 * ms, true));
	assert(since(start) < 1000 * ms);
	assert(PeekMessageW(&msg, nullptr, WM_APP, WM_APP, PM_REMOVE));
#else
	assert(!signal.inputWakes());
#endif
	return 0;
}
