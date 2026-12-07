/**
 *  Event.cpp
 *  ONScripter-RU
 *
 *  Event handler core code.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Engine/Core/ONScripter.hpp"
#include "Engine/Core/InputPolicy.hpp"
#include "Engine/Core/PerfGraph.hpp"
#include "Engine/Core/PerfProbe.hpp"
#include "Engine/Components/Async.hpp"
#include "Engine/Components/Fonts.hpp"
#include "Engine/Components/Joystick.hpp"
#include "Engine/Components/Window.hpp"
#include "Engine/Layers/Media.hpp"

#ifdef LINUX
#include <sys/types.h>
#include <sys/wait.h>
#endif

#ifdef WIN32
#include <windows.h>
#endif

#ifdef DROID
#include <jni.h>
#endif

#ifdef IOS
#include "Engine/Core/IOSLauncher.hpp"
#include "Engine/Core/TouchGestures.hpp"
#include <optional>
#include <vector>
#endif

// Process and thread CPU accounting for the performance counter.
#if defined(DROID) || defined(LINUX) || defined(MACOSX) || defined(IOS)
#include <sys/resource.h>
#include <unistd.h>
#endif
#if defined(MACOSX) || defined(IOS)
#include <mach/mach.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <numeric>
#include <string>
#include <thread>

const uint32_t MAX_TOUCH_TAP_TIMESPAN{80};
const uint32_t MAX_TOUCH_SWIPE_TIMESPAN{300};
const int EVENT_QUEUE_IDLE_WAIT_MS{8};
// The event worker's sleep with nothing pending: a safety net only, wakes end it sooner.
const int EVENT_QUEUE_LONG_WAIT_MS{250};
const float MIN_AUTO_FPS{30.0f};
const float MAX_AUTO_FPS{360.0f};
#if defined(DROID)
// A visual novel gains nothing visible from a 120 or 144 Hz panel, and on a
// device running from a battery the difference is not free. Drive the scene at
// 60 at most; ONSActivity asks the panel to settle at the same rate, so the two
// agree and no frame is shown for an uneven number of refreshes.
const float DROID_MAX_AUTO_FPS{60.0f};
#endif
// How long to idle per iteration while nothing can be seen (the mobile app in the
// background, a minimized or hidden PC window). Short enough that the return is
// picked up without a visible delay, long enough that the loop costs nothing meanwhile.
const uint32_t BACKGROUND_IDLE_MS{50};
const uint64_t NANOS_PER_MILLISECOND{1000000ULL};
const uint64_t STALE_FRAME_BASELINE_NS{250ULL * NANOS_PER_MILLISECOND};
const uint64_t FPS_DISPLAY_UPDATE_INTERVAL_NS{250ULL * NANOS_PER_MILLISECOND};
// Where the frame counter sits, in script coordinates.
const float FPS_OVERLAY_X{16.0f};
const float FPS_OVERLAY_Y{16.0f};
const uint64_t MAX_FRAME_TAIL_COMPENSATION_NS{2ULL * NANOS_PER_MILLISECOND};
#if !defined(ONS_USE_SDL3)
const float TOUCH_ACTION_THRESHOLD_X = 0.1;
const float TOUCH_ACTION_THRESHOLD_Y = 0.15;
#endif

struct FramePacingTelemetry {
	uint64_t frames{0};
	uint64_t totalFrameNanos{0};
	uint64_t maxFrameNanos{0};
	uint64_t targetFrameNanos{0};
	uint64_t waitTargetNanos{0};
	uint64_t overshootFrames{0};
	uint64_t overshootNanos{0};
	uint64_t undershootFrames{0};
	uint64_t undershootNanos{0};
	uint64_t superskipFrames{0};
	uint64_t downtimePolls{0};
	uint64_t downtimeWorkPolls{0};
	uint64_t preciseSleepCalls{0};
	uint64_t coarseSleepCalls{0};
	uint64_t spinPolls{0};
	uint64_t idleWaits{0};
	uint64_t idleNanos{0};
	uint64_t fpsDisplaySamples{0};
	uint64_t fpsDisplayTotalFrameNanos{0};
	uint64_t fpsDisplayMaxFrameNanos{0};
	double lastFpsDisplayFrameMs{0};
	double lastFpsDisplayValue{0};
	double minFpsDisplayValue{0};
	double maxFpsDisplayValue{0};
	uint64_t gameNanos{0};
	// Counted even with telemetry off: the perf overlay shows the drops.
	uint64_t presentedFrames{0};
	uint64_t droppedFlips{0};
	uint64_t keyEvents{0};
};

static FramePacingTelemetry framePacingTelemetry;

static bool framePacingTelemetryEnabled() {
	const char *value = onsSDLGetEnv("ONS_SDL3_GPU_TELEMETRY");
	return value && *value && std::strcmp(value, "0") != 0;
}

/* **************************************** *
 * Performance counter
 *
 * Opt-in, and off unless --perf-overlay (or a perf-overlay line in ons.cfg)
 * asked for it. Everything below is inert otherwise: the sampling hangs off
 * the same fps_overlay_visible check the plain counter always used.
 * **************************************** */

// One sample per presented frame. 150 of them is two and a half seconds at 60
// fps -- long enough to still hold a stutter you noticed, short enough that the
// panel stays out of the way of the game.
const size_t PERF_HISTORY_SAMPLES{150};
// FRAME, CPU, RSS, IMG, two THR rows and LONG.
const size_t PERF_BODY_LINES{7};

// Everything except the frame history is sampled on this slower cadence. Reading
// /proc costs a syscall and the pool census walks every pooled image; done per
// frame that would show up in the very numbers the panel exists to report.
const uint64_t PERF_SLOW_SAMPLE_INTERVAL_NS{500ULL * NANOS_PER_MILLISECOND};
// How long a named section keeps being shown after the script stops declaring
// it. The engine passes through gaps between waits constantly; without this
// the label would blink to SCRIPT and read as noise rather than state.
const uint64_t PERF_SECTION_HOLD_NS{600ULL * NANOS_PER_MILLISECOND};
#if defined(DROID) || defined(IOS)
// Android and iOS republish the context every frame for their touch input layer.
constexpr bool ONS_DROID_PUBLISHES_INPUT_CONTEXT{true};
#else
constexpr bool ONS_DROID_PUBLISHES_INPUT_CONTEXT{false};
#endif

struct PerfOverlayState {
	std::array<float, PERF_HISTORY_SAMPLES> frameMs{};
	size_t samplesWritten{0};

	std::array<std::string, PERF_BODY_LINES> bodyLines;

	// What the script is currently waiting for, and a colour for it. Kept apart
	// from the numbers above because it answers a different question: not how
	// fast the engine is going, but where in the game it is.
	std::string sectionLabel;
	uchar3 sectionColor{0xff, 0xff, 0xff};
	uint64_t sectionSeenNanos{0};

	uint64_t lastSlowSampleNanos{0};
	uint64_t lastProcessCpuNanos{0};
	uint64_t lastThreadCpuNanos{0};
	// Negative means the platform does not hand this out cheaply; the panel
	// prints "n/a" rather than a zero that would read as a measurement.
	double processCpuPercent{-1.0};
	double threadCpuPercent{-1.0};
	int64_t residentKb{-1};

	size_t liveImages{0};
	size_t liveTextureKb{0};
	size_t pooledImages{0};
	size_t pooledKb{0};

	unsigned cores{0};

	// iOS: how long the last tap waited between the gesture recogniser and
	// touchEvent, in ms. Negative until the first tap.
	double tapAgeMs{-1.0};

	// CPU per thread since the previous slow sample, where the platform hands it out (Apple).
	PerfProbe::ThreadTracker threadTracker;
	std::vector<PerfProbe::ThreadShare> threadShares;
	bool threadsOffered{true};
	// The last frame over 1.5x the target, and what the main thread spent in it.
	PerfProbe::LongFrame lastLongFrame;

	void push(double ms) {
		frameMs[samplesWritten % PERF_HISTORY_SAMPLES] = static_cast<float>(ms);
		++samplesWritten;
	}

	size_t filled() const {
		return std::min(samplesWritten, PERF_HISTORY_SAMPLES);
	}

	// Oldest first, so the graph reads left to right like every other one.
	float sampleAt(size_t index) const {
		const size_t oldest = samplesWritten > PERF_HISTORY_SAMPLES
		                          ? samplesWritten % PERF_HISTORY_SAMPLES
		                          : 0;
		return frameMs[(oldest + index) % PERF_HISTORY_SAMPLES];
	}
};

static PerfOverlayState perfOverlay;

/**
 * Process CPU time consumed so far, in nanoseconds, or 0 where the platform
 * does not offer it.
 *
 * Summed across threads, so a fully busy quad core reports four seconds per
 * elapsed second. That is the top(1) convention, and the one the numbers in
 * dumpsys and in Resources/Docs/Android.md are already quoted in, so the panel
 * can be compared against them directly.
 */
static uint64_t perfProcessCpuNanos() {
#if defined(WIN32)
	FILETIME creation, exit, kernel, user;
	if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
		return 0;
	auto toNanos = [](const FILETIME &ft) {
		ULARGE_INTEGER value;
		value.LowPart  = ft.dwLowDateTime;
		value.HighPart = ft.dwHighDateTime;
		return static_cast<uint64_t>(value.QuadPart) * 100; // 100 ns ticks
	};
	return toNanos(kernel) + toNanos(user);
#elif defined(DROID) || defined(LINUX) || defined(MACOSX) || defined(IOS)
	rusage usage{};
	if (getrusage(RUSAGE_SELF, &usage) != 0)
		return 0;
	auto toNanos = [](const timeval &tv) {
		return static_cast<uint64_t>(tv.tv_sec) * 1000000000ULL +
		       static_cast<uint64_t>(tv.tv_usec) * 1000ULL;
	};
	return toNanos(usage.ru_utime) + toNanos(usage.ru_stime);
#else
	return 0;
#endif
}

/**
 * CPU time consumed by the calling thread, in nanoseconds.
 *
 * This is the engine main loop, and it is the number that made the background
 * spin obvious: a loop that is waiting costs nothing here, a loop that is
 * polling reads close to 100 per cent whatever the rest of the process does.
 */
static uint64_t perfThreadCpuNanos() {
#if defined(WIN32)
	FILETIME creation, exit, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
		return 0;
	auto toNanos = [](const FILETIME &ft) {
		ULARGE_INTEGER value;
		value.LowPart  = ft.dwLowDateTime;
		value.HighPart = ft.dwHighDateTime;
		return static_cast<uint64_t>(value.QuadPart) * 100;
	};
	return toNanos(kernel) + toNanos(user);
#elif defined(CLOCK_THREAD_CPUTIME_ID)
	timespec ts{};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
		return 0;
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
#else
	return 0;
#endif
}

/**
 * Every live thread's CPU time and name, for the THR rows, or false where the
 * platform does not hand them out. Apple only: the phone has no profiler to ask
 * instead, and these are the calls one would make.
 */
static bool perfThreadSamples(std::vector<PerfProbe::ThreadSample> &samples) {
#if defined(MACOSX) || defined(IOS)
	thread_act_array_t threads   = nullptr;
	mach_msg_type_number_t count = 0;
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
		return false;
	const mach_port_t self = mach_thread_self();
	auto toNanos = [](const time_value_t &t) {
		return static_cast<uint64_t>(t.seconds) * 1000000000ULL + static_cast<uint64_t>(t.microseconds) * 1000ULL;
	};
	for (mach_msg_type_number_t i = 0; i < count; ++i) {
		thread_basic_info_data_t basic{};
		thread_identifier_info_data_t identifier{};
		thread_extended_info_data_t extended{};
		mach_msg_type_number_t basicCount      = THREAD_BASIC_INFO_COUNT;
		mach_msg_type_number_t identifierCount = THREAD_IDENTIFIER_INFO_COUNT;
		mach_msg_type_number_t extendedCount   = THREAD_EXTENDED_INFO_COUNT;
		if (thread_info(threads[i], THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&basic), &basicCount) == KERN_SUCCESS &&
		    thread_info(threads[i], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&identifier), &identifierCount) == KERN_SUCCESS) {
			std::string name;
			if (thread_info(threads[i], THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&extended), &extendedCount) == KERN_SUCCESS)
				name.assign(extended.pth_name, strnlen(extended.pth_name, sizeof(extended.pth_name)));
			samples.push_back({identifier.thread_id, toNanos(basic.user_time) + toNanos(basic.system_time), name, threads[i] == self});
		}
		mach_port_deallocate(mach_task_self(), threads[i]);
	}
	mach_port_deallocate(mach_task_self(), self);
	vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
	return true;
#else
	(void)samples;
	return false;
#endif
}

/**
 * Resident set size in KB, or -1 where it cannot be had cheaply.
 *
 * Only the /proc platforms are covered. Windows would want psapi linked and
 * macOS would want the Mach headers, and neither is worth a link-time surprise
 * on a target this change cannot be tested on -- both have a task manager that
 * answers the same question. Android, which is what the counter is for, is
 * covered.
 */
static int64_t perfResidentKb() {
#if defined(DROID) || defined(LINUX)
	std::FILE *statm = std::fopen("/proc/self/statm", "r");
	if (!statm)
		return -1;
	unsigned long long totalPages = 0, residentPages = 0;
	const int parsed = std::fscanf(statm, "%llu %llu", &totalPages, &residentPages);
	std::fclose(statm);
	if (parsed != 2)
		return -1;
	const long pageSize = sysconf(_SC_PAGESIZE);
	if (pageSize <= 0)
		return -1;
	return static_cast<int64_t>(residentPages) * pageSize / 1024;
#else
	return -1;
#endif
}

// Formats a KB count the way the panel wants it, or "n/a" for an absent value.
static std::string perfFormatKb(int64_t kilobytes) {
	if (kilobytes < 0)
		return "n/a";
	char buffer[32];
	std::snprintf(buffer, sizeof(buffer), "%.0f MB", static_cast<double>(kilobytes) / 1024.0);
	return buffer;
}

/**
 * Names the input context the script is waiting in.
 *
 * The get*_flag set is the script declaring which keys a particular wait
 * accepts, and wh.txt raises each of these in exactly one place, so they name
 * the screen rather than merely hint at it:
 *   getmclick -> *log_button_loop   (the backlog)
 *   getpage   -> the backlog, the music box and the trophy list
 *   gettab    -> *text_cwlp         (the novel's own click-wait)
 *
 * Checked most specific first: the backlog raises getpage as well.
 *
 * When no wait is declared the engine is between waits, so the label falls back
 * to event_mode, which distinguishes running script from waiting on a timer.
 */
static const char *perfSectionName(int context, uchar3 &color) {
	// Most specific first: the backlog raises the paged flag as well.
	if (context & ONScripter::InputContextBacklog) {
		color = {0xff, 0xc0, 0x40}; // amber
		return "BACKLOG";
	}
	if (context & ONScripter::InputContextPaged) {
		color = {0x60, 0xd0, 0xff}; // cyan
		return "SCROLLABLE";
	}
	if (context & ONScripter::InputContextNovel) {
		color = {0x80, 0xe0, 0x80}; // green
		return "NOVEL";
	}
	if (context & ONScripter::InputContextMenu) {
		color = {0xc0, 0xa0, 0xff}; // violet
		return "MENU";
	}
	if (context & ONScripter::InputContextText) {
		color = {0xa0, 0xd0, 0xa0};
		return "TEXT";
	}
	return nullptr; // nothing declared; the caller decides what to show
}

/**
 * Records the section for the panel, holding the last named one briefly.
 *
 * Called every frame rather than on the panel's own cadence. The script spends
 * a good part of its time between waits with nothing declared, so sampling this
 * four times a second lands in those gaps often enough to be misleading -- the
 * first version of this read SCRIPT while a menu was plainly on screen.
 */
static void perfNoteSection(int context, uint64_t nowNanos) {
	uchar3 color{0xff, 0xff, 0xff};
	if (const char *name = perfSectionName(context, color)) {
		perfOverlay.sectionLabel     = name;
		perfOverlay.sectionColor     = color;
		perfOverlay.sectionSeenNanos = nowNanos;
		return;
	}

	if (perfOverlay.sectionSeenNanos != 0 &&
	    nowNanos - perfOverlay.sectionSeenNanos < PERF_SECTION_HOLD_NS)
		return; // still inside the hold; keep showing what it was

	perfOverlay.sectionLabel = (context & ONScripter::InputContextBusy) ? "WAIT" : "SCRIPT";
	perfOverlay.sectionColor = {0x90, 0x90, 0x90};
}

static std::string perfFormatPercent(double percent) {
	if (percent < 0.0)
		return "n/a";
	char buffer[32];
	std::snprintf(buffer, sizeof(buffer), "%.0f %%", percent);
	return buffer;
}

enum {
	ONS_MUSIC_EVENT,
	ONS_SEQMUSIC_EVENT,
	ONS_GESTURE_TICK_EVENT, // iOS only; consumed by the event thread, never queued for the engine
};

static Direction getDirection(SDL_Scancode code) {
	switch (code) {
		case SDL_SCANCODE_RIGHT:
		case SDL_SCANCODE_KP_6:
			return Direction::RIGHT;
		case SDL_SCANCODE_UP:
		case SDL_SCANCODE_KP_8:
			return Direction::UP;
		case SDL_SCANCODE_DOWN:
		case SDL_SCANCODE_KP_2:
			return Direction::DOWN;
		default:
			return Direction::LEFT;
	}
}

extern bool ext_music_play_once_flag;
bool ext_music_play_once_flag = false;

/* **************************************** *
 * Callback functions
 * **************************************** */

extern "C" void musicFinishCallback();
void seqmusicCallback(int sig);
extern "C" void waveCallback(int channel);

extern "C" void musicFinishCallback() {
	SDL_Event event;
	event.type      = SDL_USEREVENT;
	event.user.code = ONS_MUSIC_EVENT;
	SDL_PushEvent(&event);
	eventWorkerWork.notify(); // SDL's watch woke the event worker before the add; this wake comes after it
}

void seqmusicCallback(int /*sig*/) {
#ifdef LINUX
	int status;
	wait(&status);
#endif
	if (!ext_music_play_once_flag) {
		SDL_Event event;
		event.type      = SDL_USEREVENT;
		event.user.code = ONS_SEQMUSIC_EVENT;
		SDL_PushEvent(&event);
	}
}

extern "C" void waveCallback(int channel) {
	SDL_Event event;
	event.type      = ONS_CHUNK_EVENT;
	event.user.code = channel;
	SDL_PushEvent(&event);
	eventWorkerWork.notify(); // after the add, as in musicFinishCallback
}

#if defined(IOS)
/* **************************************** *
 * iOS touch gestures
 * **************************************** */

// Marks the touches the recogniser sends back, so they bypass it and reach the
// finger grouping in fetchEventsToQueue as clicks, the way Android's do.
static constexpr SDL_TouchID kSyntheticTouchId = 0x4F4E5354; // "ONST"; UIKit's ids are small

// Only the event-fetching thread touches these.
static std::optional<TouchGestures::Recognizer> iosGestures;
static SDL_TimerID iosGestureTimer{0};
static uint64_t iosGestureTimerAt{0};

static Uint32 iosGestureTimerFired(void * /*userdata*/, SDL_TimerID /*timerID*/, Uint32 /*interval*/) {
	SDL_Event event{};
	event.type      = SDL_USEREVENT;
	event.user.code = ONS_GESTURE_TICK_EVENT;
	SDL_PushEvent(&event);
	eventWorkerWork.notify(); // after the add, as in musicFinishCallback
	return 0;                 // one shot: rescheduled after every tick
}

static void iosPushKey(SDL_WindowID windowID, SDL_Scancode scancode, SDL_Keycode key, SDL_Keymod mod, bool down) {
	SDL_Event event{};
	event.type         = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
	event.key.windowID = windowID;
	event.key.scancode = scancode;
	event.key.key      = key;
	event.key.mod      = mod;
	event.key.down     = down;
	SDL_PushEvent(&event);
}

// Turns the recogniser's actions into events the engine already handles. A click
// is one finger down and up whose finger id is the finger count, which touchEvent
// turns into a mouse button: the shape the grouping in fetchEventsToQueue builds
// from TouchInput.java's separate fingers, without its MAX_TOUCH_TAP_TIMESPAN hold.
static void iosPushGestureActions(const std::vector<TouchGestures::Action> &actions, SDL_Window *window,
                                  int pixelW, int pixelH, float pointsPerPixelX, float pointsPerPixelY) {
	using Kind               = TouchGestures::Action::Kind;
	const SDL_WindowID winID = SDL_GetWindowID(window);

	auto motion = [&](float x, float y) {
		SDL_Event event{};
		event.type            = SDL_EVENT_MOUSE_MOTION;
		event.motion.windowID = winID;
		event.motion.x        = x * pointsPerPixelX;
		event.motion.y        = y * pointsPerPixelY;
		onsSetTouchPointer(static_cast<int>(event.motion.x), static_cast<int>(event.motion.y));
		SDL_PushEvent(&event);
	};
	auto finger = [&](Uint32 type, int fingers, float x, float y) {
		SDL_Event event{};
		event.type             = type;
		event.tfinger.touchID  = kSyntheticTouchId;
		event.tfinger.fingerID = fingers;
		event.tfinger.x        = x / pixelW;
		event.tfinger.y        = y / pixelH;
		event.tfinger.pressure = 1.0f;
		event.tfinger.windowID = winID;
		SDL_PushEvent(&event);
	};

	for (const auto &action : actions) {
		switch (action.kind) {
			case Kind::Motion:
				motion(action.x, action.y);
				break;
			case Kind::Click:
				motion(action.x, action.y);
				finger(SDL_EVENT_FINGER_DOWN, action.fingers, action.x, action.y);
				finger(SDL_EVENT_FINGER_UP, action.fingers, action.x, action.y);
				break;
			case Kind::Wheel: {
				SDL_Event event{};
				event.type            = SDL_EVENT_MOUSE_WHEEL;
				event.wheel.windowID  = winID;
				event.wheel.y         = action.wheelTicks;
				event.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
				SDL_PushEvent(&event);
				break;
			}
			case Kind::Key: {
				// Indexed by TouchGestures::Key.
				static constexpr struct {
					SDL_Scancode scancode;
					SDL_Keycode key;
				} keys[] = {{SDL_SCANCODE_S, SDLK_S}, {SDL_SCANCODE_A, SDLK_A}, {SDL_SCANCODE_TAB, SDLK_TAB},
				            {SDL_SCANCODE_M, SDLK_M}, {SDL_SCANCODE_PAGEUP, SDLK_PAGEUP}, {SDL_SCANCODE_PAGEDOWN, SDLK_PAGEDOWN}};
				const auto &k        = keys[static_cast<int>(action.key)];
				const SDL_Keymod mod = action.alt ? SDL_KMOD_LALT : SDL_KMOD_NONE;
				// The engine tracks Alt from its own key events, so it is pressed around the key.
				if (action.alt)
					iosPushKey(winID, SDL_SCANCODE_LALT, SDLK_LALT, SDL_KMOD_LALT, true);
				iosPushKey(winID, k.scancode, k.key, mod, true);
				iosPushKey(winID, k.scancode, k.key, mod, false);
				if (action.alt)
					iosPushKey(winID, SDL_SCANCODE_LALT, SDLK_LALT, SDL_KMOD_NONE, false);
				break;
			}
		}
	}
}

// Feeds real touches and timer ticks to the recogniser. True when it took the event.
static bool iosGestureEvent(const SDL_Event &event, SDL_Window *window, int context) {
	const bool tick      = event.type == SDL_USEREVENT && event.user.code == ONS_GESTURE_TICK_EVENT;
	const bool realTouch = (event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_FINGER_MOTION ||
	                        event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_FINGER_CANCELED) &&
	                       event.tfinger.touchID != kSyntheticTouchId;
	if (!tick && !realTouch)
		return false;

	int pixelW = 0, pixelH = 0, pointW = 0, pointH = 0;
	SDL_GetWindowSizeInPixels(window, &pixelW, &pixelH);
	SDL_GetWindowSize(window, &pointW, &pointH);
	if (pixelW <= 0 || pixelH <= 0 || pointW <= 0 || pointH <= 0)
		return true;
	// The thresholds are Android's, in pixels; its touch slop is 8 dp, so 8 points here.
	if (!iosGestures)
		iosGestures.emplace(pixelW, pixelH, 8 * SDL_GetWindowDisplayScale(window));
	iosGestures->setSurface(pixelW, pixelH);

	std::vector<TouchGestures::Action> actions;
	if (tick) {
		iosGestureTimer = 0;
		iosGestures->tick(SDL_GetTicks(), actions);
	} else {
		const auto &f     = event.tfinger;
		const float x     = f.x * pixelW;
		const float y     = f.y * pixelH;
		const uint64_t ms = event.common.timestamp / 1000000; // same clock as SDL_GetTicks
		switch (event.type) {
			case SDL_EVENT_FINGER_DOWN:
				iosGestures->fingerDown(f.fingerID, x, y, ms, context, actions);
				break;
			case SDL_EVENT_FINGER_MOTION:
				iosGestures->fingerMove(f.fingerID, x, y, ms, actions);
				break;
			case SDL_EVENT_FINGER_UP:
				iosGestures->fingerUp(f.fingerID, x, y, ms, context, actions);
				break;
			default: // the system took the touch over (a call, a system gesture)
				iosGestures->cancel();
				break;
		}
	}

	if (const auto next = iosGestures->nextDeadline(); next && (!iosGestureTimer || *next < iosGestureTimerAt)) {
		if (iosGestureTimer)
			SDL_RemoveTimer(iosGestureTimer);
		const uint64_t now = SDL_GetTicks();
		iosGestureTimerAt  = *next;
		iosGestureTimer    = SDL_AddTimer(*next > now ? static_cast<Uint32>(*next - now) : 1, iosGestureTimerFired, nullptr);
	}

	iosPushGestureActions(actions, window, pixelW, pixelH, pointW / static_cast<float>(pixelW), pointH / static_cast<float>(pixelH));
	return true;
}
#endif

void ONScripter::flushEventSub(SDL_Event &event) {
	//event related to streaming media
	if (event.user.code == ONS_MUSIC_EVENT && event.type == SDL_USEREVENT) {
		if (music_play_loop_flag ||
		    (cd_play_loop_flag && !cdaudio_flag)) {
			stopBGM(true);
			if (music_file_name)
				playSoundThreaded(music_file_name, SOUND_MUSIC, true);
			else
				playCDAudio();
		} else {
			stopBGM(false);
		}
	} else if (event.user.code == ONS_SEQMUSIC_EVENT && event.type == SDL_USEREVENT) {
		ext_music_play_once_flag = !seqmusic_play_loop_flag;
		Mix_FreeMusic(seqmusic_info);
		playSequencedMusic(seqmusic_play_loop_flag);
	} else if (event.type == ONS_CHUNK_EVENT) { // for processing btntime2 and automode correctly
		uint32_t ch = event.user.code;
		if (wave_sample[ch]) {
			if (ch >= ONS_MIX_CHANNELS || !channel_preloaded[ch]) {
				//don't free preloaded channels
				wave_sample[ch] = nullptr;
			}
			if (ch == MIX_LOOPBGM_CHANNEL0 &&
			    loop_bgm_name[1] &&
			    wave_sample[MIX_LOOPBGM_CHANNEL1])
				Mix_PlayChannel(MIX_LOOPBGM_CHANNEL1,
				                wave_sample[MIX_LOOPBGM_CHANNEL1]->chunk, -1);
			if (ch == 0 && bgmdownmode_flag)
				setCurMusicVolume(music_volume);
		}
	}
}

static std::atomic<bool> eventsArrived{false};
static SDL_SpinLock fetchedEventQueueLock{0};

void ONScripter::flushEvent() {
	SDL_Event event{};

	while (!localEventQueue.empty() || updateEventQueue()) {
		event = localEventQueue.back();
		localEventQueue.pop_back();
		flushEventSub(event);
	}
}

static uint64_t highResolutionTicksNanos() {
	return WorkSchedule::now();
}

void ONScripter::handleSDLEvents() {
	updateEventQueue();

	// Process some checks before returning from runEventLoop (at least automode/voicewait related)
	SDL_Event event{};
	event.type      = ONS_UPKEEP_EVENT;
	event.user.code = -1;
	localEventQueue.emplace_front(event);

	// Make sure we return from runEventLoop when we run out of events
	event           = SDL_Event{};
	event.type      = ONS_EVENT_BATCH_END;
	event.user.code = -1;
	localEventQueue.emplace_front(event);

	runEventLoop();

	while (takeEventsOut(ONS_EVENT_BATCH_END))
		;
	while (takeEventsOut(ONS_UPKEEP_EVENT))
		;
}

bool ONScripter::takeEventsOut(uint32_t type) {
	auto it = localEventQueue.begin();
	bool has{false};
	while (it != localEventQueue.end()) {
		if (it->type == type) {
			it  = localEventQueue.erase(it);
			has = true;
		} else
			++it;
	}

	return has;
}

bool ONScripter::updateEventQueue() {
	if (!eventsArrived.load(std::memory_order_acquire))
		return false;

	SDL_AtomicLock(&fetchedEventQueueLock);
	if (fetchedEventQueue.empty()) {
		eventsArrived.store(false, std::memory_order_release);
		SDL_AtomicUnlock(&fetchedEventQueueLock);
		return false;
	}

	while (!fetchedEventQueue.empty()) {
		localEventQueue.emplace_front(fetchedEventQueue.back());
		fetchedEventQueue.pop_back();
	}

	eventsArrived.store(false, std::memory_order_release);
	SDL_AtomicUnlock(&fetchedEventQueueLock);
	return true;
}

void ONScripter::fetchEventsToQueue() {
	uint32_t lastTimeStamp{0};

	auto pushEvent = [this](const SDL_Event &event) {
		SDL_AtomicLock(&fetchedEventQueueLock);
		fetchedEventQueue.emplace_front(event);
		eventsArrived.store(true, std::memory_order_release);
		SDL_AtomicUnlock(&fetchedEventQueueLock);
		mainThreadWork.notify();
	};

	auto pushFingerEvents = [this, &lastTimeStamp, pushEvent](bool force = false) {
		for (size_t i = 0; i < 2; ++i) {
			if (fingerEventActive[i]) {
				auto &fingerEvent = fingerEvents[i];
				//sendToLog(LogLevel::Error, "Pushing finger event %s force %d at %d by %d, current %d\n",
				//			fingerEvent.type == SDL_FINGERUP ? "up" : "down", force,
				//			fingerEvent.common.timestamp, lastTimeStamp, SDL_GetTicks());
				if (force || InputPolicy::fingerFlushInMs(onsEventTimestampMs(fingerEvent),
				                                          lastTimeStamp == 0 ? (lastTimeStamp = static_cast<uint32_t>(SDL_GetTicks())) : lastTimeStamp,
				                                          MAX_TOUCH_TAP_TIMESPAN) == 0) {
					pushEvent(fingerEvent);
					fingerEventActive[i] = false;
				}
			}
		}
	};

	SDL_Event event{};
	SDL_Event tmp_event{};

	// Take the next event, parking this thread when there is nothing to take.
	// False when it gave up waiting: the caller then flushes held fingers and
	// asyncLoop checks for shutdown.
#if defined(WIN32) || defined(MACOSX) || defined(IOS)
	auto nextEvent = [this](SDL_Event *e) -> bool {
		// Only the main thread pumps (pumpEvents): SDL_PumpEvents, SDL_PollEvent and
		// SDL_WaitEvent* are main-thread work. The watch in initSDL wakes this thread
		// for every event SDL adds, from any thread, but before the add: a look right
		// after a wake can still find the queue empty. So after new wakes, look again
		// within 1 ms, then 8 ms, before the long sleep. pumpEvents and the engine's
		// own pushes (musicFinishCallback and the like) also wake it after their adds.
		static uint64_t emptyAt{WorkSchedule::Never}; // wake count at the last empty look
		static int emptyLooks{0};                     // empty looks in a row since it changed
		for (;;) {
			const uint64_t observed = eventWorkerWork.snapshot();
			if (async.threadShutdownRequested) // endThreads notifies after setting it
				return false;
			// Below 0 once SDL's event queue has shut down: that waits like an empty queue.
			if (SDL_PeepEvents(e, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) > 0)
				return true;
			if (observed != emptyAt) {
				emptyAt    = observed;
				emptyLooks = 0;
			}
			uint64_t wait = emptyLooks == 0 ? NANOS_PER_MILLISECOND :
			                emptyLooks == 1 ? EVENT_QUEUE_IDLE_WAIT_MS * NANOS_PER_MILLISECOND :
			                                  EVENT_QUEUE_LONG_WAIT_MS * NANOS_PER_MILLISECOND;
			emptyLooks = std::min(emptyLooks + 1, 2);
			const uint32_t nowMs = static_cast<uint32_t>(SDL_GetTicks());
			for (size_t i = 0; i < 2; ++i)
				if (fingerEventActive[i]) // pushFingerEvents passes it on once this is 0
					wait = std::min<uint64_t>(wait, InputPolicy::fingerFlushInMs(onsEventTimestampMs(fingerEvents[i]), nowMs, MAX_TOUCH_TAP_TIMESPAN) *
					                                    NANOS_PER_MILLISECOND);
			if (!eventWorkerWork.waitUntil(observed, WorkSchedule::now() + wait))
				return false;
		}
	};
#else
	// SDL_WaitEventTimeout is the natural way to write that and is what Linux
	// gets: SDL waits on the display connection there. On Android it does not
	// block -- it polls. The thread reported sixteen voluntary context switches
	// in five seconds, none of them a wait, while burning a full core with the
	// game sitting still on the title screen. Polling and sleeping by hand costs
	// the same 8ms of latency and actually yields the CPU.
	auto nextEvent = [](SDL_Event *e) -> bool {
#if defined(DROID)
		if (SDL_PollEvent(e))
			return true;
		SDL_Delay(EVENT_QUEUE_IDLE_WAIT_MS);
		return false;
#else
		return SDL_WaitEventTimeout(e, EVENT_QUEUE_IDLE_WAIT_MS) != 0;
#endif
	};
#endif

	// Finger events the grouping below counts into a mouse button. None on iOS:
	// real touches go to the recogniser, whose clicks already carry the finger
	// count, and grouping them would hold each tap for MAX_TOUCH_TAP_TIMESPAN.
	auto isGroupedFinger = [](const SDL_Event &e) {
#if defined(IOS)
		(void)e;
		return false;
#else
		return e.type == SDL_FINGERDOWN || e.type == SDL_FINGERUP;
#endif
	};

	while (nextEvent(&event)) {
#if defined(IOS)
		if (iosGestureEvent(event, window.sdlWindow(), publishedInputContext()))
			continue;
#endif
		// ignore continuous SDL_MOUSEMOTION
		while (event.type == SDL_MOUSEMOTION) {
			if (SDL_PeepEvents(&tmp_event, 1, SDL_PEEKEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) <= 0)
				break;
			if (tmp_event.type != SDL_MOUSEMOTION)
				break;
			SDL_PeepEvents(&tmp_event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT);
			event = tmp_event;
		}

		// group finger events
		bool queueEmpty{false};
		while (isGroupedFinger(event)) {
			const size_t fingerIndex = event.type == SDL_FINGERUP ? 1 : 0;
			auto &finger             = fingerEvents[fingerIndex];
			bool &fingerActive       = fingerEventActive[fingerIndex];
			//sendToLog(LogLevel::Error, "Found finger %s event %d from %lld (%f, %f, %f, %f, %f) current %d has %d fingers\n",
			//			event.type == SDL_FINGERUP ? "up" : "down",
			//			event->common.timestamp, event->tfinger.touchId, event->tfinger.x, event->tfinger.y,
			//			event->tfinger.dx, event->tfinger.dy, event->tfinger.pressure,
			//			fingerActive ? finger.common.timestamp : -1, fingerActive ? (uint32_t)onsTouchFingerId(finger.tfinger) : 0);
			if (fingerActive && onsEventTimestampMs(finger) + MAX_TOUCH_TAP_TIMESPAN >= onsEventTimestampMs(event)) {
				onsTouchFingerId(finger.tfinger)++;
			} else {
				if (fingerActive)
					pushFingerEvents(true);
				finger = event;
				fingerActive = true;
				onsTouchFingerId(finger.tfinger) = 1;
			}

			if (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) <= 0) {
				queueEmpty = true;
				break;
			}
		}

		if (!queueEmpty) {
			//sendToLog(LogLevel::Error, "Updating from %d last timestamp with %d current %d\n",
			//			event->type, event->common.timestamp, SDL_GetTicks());
			lastTimeStamp = onsEventTimestampMs(event);
			pushEvent(event);
		}
	}

	pushFingerEvents();
}

float ONScripter::effectiveRefreshRate() const {
	if (forced_fps > 0)
		return static_cast<float>(forced_fps);

	float detected_fps = window.currentDisplayRefreshRate();
	if (detected_fps >= MIN_AUTO_FPS && detected_fps <= MAX_AUTO_FPS) {
#if defined(DROID)
		return std::min(detected_fps, DROID_MAX_AUTO_FPS);
#elif defined(IOS)
		// Low Power Mode or a hot phone holds the display at 60 Hz; waitEvent's
		// once-a-second probe picks the change up and drops it when it clears.
		const int cap = IOSLauncher::displayRateCapHz();
		return cap > 0 ? std::min(detected_fps, static_cast<float>(cap)) : detected_fps;
#else
		return detected_fps;
#endif
	}

	if (game_fps > 0)
		return static_cast<float>(game_fps);
	return DEFAULT_FPS;
}

double ONScripter::currentScriptFrameDeltaScale() const {
	const int authoredFps = game_fps > 0 ? game_fps : DEFAULT_FPS;
	if (current_game_state_advance_nanos == 0 || authoredFps <= 0)
		return 1.0;

	return static_cast<double>(current_game_state_advance_nanos) *
	       static_cast<double>(authoredFps) / 1000000000.0;
}

void ONScripter::toggleFpsOverlay() {
	// The toggle only reaches an overlay the configuration asked for. Without
	// that there is nothing to show and no sampling running to show it from.
	if (!perf_overlay_enabled) {
		sendToLog(LogLevel::Info, "FPS overlay is off; enable it with --perf-overlay or a perf-overlay line in ons.cfg\n");
		return;
	}

	fps_overlay_visible          = !fps_overlay_visible;
	fps_overlay_dirty            = true;
	fps_overlay_refresh_required = true;

	if (fps_overlay_text.empty())
		fps_overlay_text = "FPS --.-";

	sendToLog(LogLevel::Info, "turned %s FPS overlay\n", fps_overlay_visible ? "on" : "off");
}

/**
 * Takes one frame of samples and, four times a second, rebuilds the panel text.
 *
 * averageFrameMs is the smoothed value the headline fps is derived from, so the
 * number does not flicker. lastFrameMs is the frame that just went out, unsmoothed,
 * because a graph that averages away spikes is a graph that hides the only thing
 * worth looking at.
 */
void ONScripter::updateFpsCounter(double averageFrameMs, double lastFrameMs) {
	if (averageFrameMs <= 0.0)
		return;

	displayed_fps = 1000.0 / averageFrameMs;

	if (!perf_overlay_enabled) {
		// Plain counter: the headline only, and none of the sampling below.
		static uint64_t lastPlainUpdateNanos = 0;
		const uint64_t plainNowNanos         = highResolutionTicksNanos();
		if (!fps_overlay_text.empty() &&
		    plainNowNanos - lastPlainUpdateNanos < FPS_DISPLAY_UPDATE_INTERVAL_NS)
			return;
		lastPlainUpdateNanos = plainNowNanos;

		char label[32];
		std::snprintf(label, sizeof(label), "FPS %.1f", displayed_fps);
		if (fps_overlay_text != label) {
			fps_overlay_text  = label;
			fps_overlay_dirty = true;
		}
		return;
	}

	const double frameMs  = lastFrameMs > 0.0 ? lastFrameMs : averageFrameMs;
	const double targetMs = 1000.0 / std::max(1.0f, effectiveRefreshRate());
	perfOverlay.push(frameMs);
	// The probes count on this thread only, and only once the panel is on.
	if (!PerfProbe::onWatchedThread())
		PerfProbe::watchThisThread();
	PerfProbe::takeFrame(frameMs, targetMs, perfOverlay.lastLongFrame);

	const uint64_t nowNanos = highResolutionTicksNanos();

	// The costly samples run on their own, slower cadence.
	if (perfOverlay.lastSlowSampleNanos == 0 ||
	    nowNanos - perfOverlay.lastSlowSampleNanos >= PERF_SLOW_SAMPLE_INTERVAL_NS) {
		const uint64_t elapsedNanos = nowNanos - perfOverlay.lastSlowSampleNanos;
		const uint64_t processNanos = perfProcessCpuNanos();
		const uint64_t threadNanos  = perfThreadCpuNanos();

		if (perfOverlay.lastSlowSampleNanos != 0 && elapsedNanos > 0) {
			if (processNanos > 0 && processNanos >= perfOverlay.lastProcessCpuNanos)
				perfOverlay.processCpuPercent =
				    static_cast<double>(processNanos - perfOverlay.lastProcessCpuNanos) * 100.0 /
				    static_cast<double>(elapsedNanos);
			if (threadNanos > 0 && threadNanos >= perfOverlay.lastThreadCpuNanos)
				perfOverlay.threadCpuPercent =
				    static_cast<double>(threadNanos - perfOverlay.lastThreadCpuNanos) * 100.0 /
				    static_cast<double>(elapsedNanos);
		}

		std::vector<PerfProbe::ThreadSample> threads;
		perfOverlay.threadsOffered = perfThreadSamples(threads);
		if (perfOverlay.threadsOffered)
			perfOverlay.threadShares = perfOverlay.threadTracker.update(threads, elapsedNanos);

		perfOverlay.lastProcessCpuNanos = processNanos;
		perfOverlay.lastThreadCpuNanos  = threadNanos;
		perfOverlay.lastSlowSampleNanos = nowNanos;
		perfOverlay.residentKb          = perfResidentKb();
		if (perfOverlay.cores == 0)
			perfOverlay.cores = std::thread::hardware_concurrency();

#if defined(ONS_USE_SDL3)
		// What the engine itself is holding, as opposed to what dumpsys attributes
		// to the process. The gap between the two is the driver allocation the
		// Android backlog is still trying to account for.
		size_t images = 0, textureBytes = 0, pixelBytes = 0;
		GPU_GetLiveImageMemory(images, textureBytes, pixelBytes);
		perfOverlay.liveImages    = images;
		perfOverlay.liveTextureKb = (textureBytes + pixelBytes) / 1024;
#endif
		const auto pooled        = gpu.pooledImageCensus();
		perfOverlay.pooledImages = pooled.images;
		perfOverlay.pooledKb     = pooled.bytes / 1024;
	}

	static uint64_t lastOverlayUpdateNanos = 0;
	if (lastOverlayUpdateNanos != 0 &&
	    nowNanos - lastOverlayUpdateNanos < FPS_DISPLAY_UPDATE_INTERVAL_NS)
		return;
	lastOverlayUpdateNanos = nowNanos;

	// Best and worst frame across the whole history, which is what the low and
	// high figures report -- an average would never show the frame that hitched.
	double bestMs = 0.0, worstMs = 0.0;
	for (size_t i = 0, count = perfOverlay.filled(); i < count; ++i) {
		const double ms = perfOverlay.sampleAt(i);
		if (ms <= 0.0)
			continue;
		if (bestMs == 0.0 || ms < bestMs)
			bestMs = ms;
		if (ms > worstMs)
			worstMs = ms;
	}

	// Presents the renderer dropped during the last full second.
	static uint64_t dropWindowStartNanos = 0, dropsAtWindowStart = 0, dropsLastSecond = 0;
	if (dropWindowStartNanos == 0 || nowNanos - dropWindowStartNanos >= 1000 * NANOS_PER_MILLISECOND) {
		dropsLastSecond      = dropWindowStartNanos ? framePacingTelemetry.droppedFlips - dropsAtWindowStart : 0;
		dropsAtWindowStart   = framePacingTelemetry.droppedFlips;
		dropWindowStartNanos = nowNanos;
	}

	char buffer[192];
	std::snprintf(buffer, sizeof(buffer), "FPS %.1f   low %.1f   high %.1f",
	              displayed_fps,
	              worstMs > 0.0 ? 1000.0 / worstMs : 0.0,
	              bestMs > 0.0 ? 1000.0 / bestMs : 0.0);
	fps_overlay_text = buffer;

	std::snprintf(buffer, sizeof(buffer), "FRAME %.1f ms   worst %.1f ms   target %.1f ms",
	              averageFrameMs, worstMs, targetMs);
	perfOverlay.bodyLines[0] = buffer;

	std::snprintf(buffer, sizeof(buffer), "CPU %s   loop %s   %u cores",
	              perfFormatPercent(perfOverlay.processCpuPercent).c_str(),
	              perfFormatPercent(perfOverlay.threadCpuPercent).c_str(),
	              perfOverlay.cores);
	perfOverlay.bodyLines[1] = buffer;
#if defined(IOS)
	// On this line, not FRAME's: that one already fills the panel's width.
	if (perfOverlay.tapAgeMs >= 0.0) {
		std::snprintf(buffer, sizeof(buffer), "   tap %.1f ms", perfOverlay.tapAgeMs);
		perfOverlay.bodyLines[1] += buffer;
	}
#endif

	// drop is on this short row: on FRAME's it fell past the panel's edge, and on iOS (no
	// monospace face, so the wider game font) the whole number was cut off.
	std::snprintf(buffer, sizeof(buffer), "RSS %s   GPU %s   drop %llu",
	              perfFormatKb(perfOverlay.residentKb).c_str(),
	              perfFormatKb(static_cast<int64_t>(perfOverlay.liveTextureKb)).c_str(),
	              static_cast<unsigned long long>(dropsLastSecond));
	perfOverlay.bodyLines[2] = buffer;

	std::snprintf(buffer, sizeof(buffer), "IMG %llu live   POOL %llu img %s",
	              static_cast<unsigned long long>(perfOverlay.liveImages),
	              static_cast<unsigned long long>(perfOverlay.pooledImages),
	              perfFormatKb(static_cast<int64_t>(perfOverlay.pooledKb)).c_str());
	perfOverlay.bodyLines[3] = buffer;

	// Who else uses the CPU (four busiest threads besides this one), and what held the last long frame.
	perfOverlay.bodyLines[4] =
	    perfOverlay.threadsOffered ? PerfProbe::formatThreadRow(perfOverlay.threadShares, 0) : "THR n/a";
	perfOverlay.bodyLines[5] =
	    perfOverlay.threadsOffered ? PerfProbe::formatThreadRow(perfOverlay.threadShares, 2) : "";
	perfOverlay.bodyLines[6] = PerfProbe::formatLongFrame(perfOverlay.lastLongFrame);

	fps_overlay_dirty = true;
}

void ONScripter::printFramePacingTelemetry() const {
	if (!framePacingTelemetryEnabled() || framePacingTelemetry.frames == 0)
		return;

	const double averageFrameMs = static_cast<double>(framePacingTelemetry.totalFrameNanos) /
	                              static_cast<double>(framePacingTelemetry.frames) /
	                              static_cast<double>(NANOS_PER_MILLISECOND);
	const double maxFrameMs = static_cast<double>(framePacingTelemetry.maxFrameNanos) /
	                          static_cast<double>(NANOS_PER_MILLISECOND);
	const double targetFrameMs = static_cast<double>(framePacingTelemetry.targetFrameNanos) /
	                             static_cast<double>(NANOS_PER_MILLISECOND);
	const double waitTargetMs = static_cast<double>(framePacingTelemetry.waitTargetNanos) /
	                            static_cast<double>(NANOS_PER_MILLISECOND);
	const double fpsDisplayAverageFrameMs = framePacingTelemetry.fpsDisplaySamples
	                                            ? static_cast<double>(framePacingTelemetry.fpsDisplayTotalFrameNanos) /
	                                                  static_cast<double>(framePacingTelemetry.fpsDisplaySamples) /
	                                                  static_cast<double>(NANOS_PER_MILLISECOND)
	                                            : 0.0;
	const double fpsDisplayMaxFrameMs = static_cast<double>(framePacingTelemetry.fpsDisplayMaxFrameNanos) /
	                                    static_cast<double>(NANOS_PER_MILLISECOND);
	const double presented = static_cast<double>(std::max<uint64_t>(framePacingTelemetry.presentedFrames, 1));
	const double gameTimeRatio = framePacingTelemetry.totalFrameNanos
	                                 ? static_cast<double>(framePacingTelemetry.gameNanos) /
	                                       static_cast<double>(framePacingTelemetry.totalFrameNanos)
	                                 : 0.0;
	std::printf("Frame pacing telemetry: frames=%llu average_frame_ms=%.3f max_frame_ms=%.3f "
	            "target_frame_ms=%.3f wait_target_ms=%.3f overshoot_frames=%llu overshoot_ms=%.3f "
	            "downtime_polls=%llu downtime_work_polls=%llu precise_sleep_calls=%llu "
	            "coarse_sleep_calls=%llu spin_polls=%llu fps_display_samples=%llu "
	            "fps_display_average_frame_ms=%.3f fps_display_max_frame_ms=%.3f "
	            "last_fps_display_frame_ms=%.3f last_fps_display_value=%.3f "
	            "min_fps_display_value=%.3f max_fps_display_value=%.3f "
	            "idle_waits=%llu idle_ms=%.3f presented_frames=%llu dropped_flips=%llu "
	            "hud_px_per_frame=%.0f composite_px_per_frame=%.0f game_time_ratio=%.3f key_events=%llu "
	            "undershoot_frames=%llu undershoot_ms=%.3f superskip_frames=%llu\n",
	            static_cast<unsigned long long>(framePacingTelemetry.frames),
	            averageFrameMs,
	            maxFrameMs,
	            targetFrameMs,
	            waitTargetMs,
	            static_cast<unsigned long long>(framePacingTelemetry.overshootFrames),
	            static_cast<double>(framePacingTelemetry.overshootNanos) /
	                static_cast<double>(NANOS_PER_MILLISECOND),
	            static_cast<unsigned long long>(framePacingTelemetry.downtimePolls),
	            static_cast<unsigned long long>(framePacingTelemetry.downtimeWorkPolls),
	            static_cast<unsigned long long>(framePacingTelemetry.preciseSleepCalls),
	            static_cast<unsigned long long>(framePacingTelemetry.coarseSleepCalls),
	            static_cast<unsigned long long>(framePacingTelemetry.spinPolls),
	            static_cast<unsigned long long>(framePacingTelemetry.fpsDisplaySamples),
	            fpsDisplayAverageFrameMs,
	            fpsDisplayMaxFrameMs,
	            framePacingTelemetry.lastFpsDisplayFrameMs,
	            framePacingTelemetry.lastFpsDisplayValue,
	            framePacingTelemetry.minFpsDisplayValue,
	            framePacingTelemetry.maxFpsDisplayValue,
	            static_cast<unsigned long long>(framePacingTelemetry.idleWaits),
	            static_cast<double>(framePacingTelemetry.idleNanos) / NANOS_PER_MILLISECOND,
	            static_cast<unsigned long long>(framePacingTelemetry.presentedFrames),
	            static_cast<unsigned long long>(framePacingTelemetry.droppedFlips),
	            static_cast<double>(hud_redraw_pixels) / presented,
	            static_cast<double>(composite_pixels) / presented,
	            gameTimeRatio,
	            static_cast<unsigned long long>(framePacingTelemetry.keyEvents),
	            static_cast<unsigned long long>(framePacingTelemetry.undershootFrames),
	            static_cast<double>(framePacingTelemetry.undershootNanos) / NANOS_PER_MILLISECOND,
	            static_cast<unsigned long long>(framePacingTelemetry.superskipFrames));
}

// Where the counter is on screen, in script coordinates (empty until it has been drawn once).
RenderRect ONScripter::fpsOverlayRect() {
	if (!fps_overlay_gpu)
		return {};
	return {FPS_OVERLAY_X, FPS_OVERLAY_Y, static_cast<float>(fps_overlay_gpu->w), static_cast<float>(fps_overlay_gpu->h)};
}

/**
 * Draws the counter into its own cached texture and blits that to the screen.
 *
 * The texture is rebuilt only when the text changes, which is four times a
 * second. That matters more than it looks: a counter that costs a text layout
 * and a few hundred rectangles every frame changes the frame time it is there to
 * report. The graph still shows every frame, because the history is sampled per
 * frame and only drawn on the slower cadence.
 */
void ONScripter::drawFpsOverlay() {
	if (!fps_overlay_visible || !screen_target)
		return;

	const bool detailed = perf_overlay_enabled;

	// Sized from the monospace advance, 0.6 em: the longest row is 46 characters,
	// so at 17 px that is 460 px of text and the panel has to be at least 484
	// wide. Undersizing it does not merely crop -- the row wraps, and the wrapped
	// remainder lands on top of the row below. The fallback face measures 0.603,
	// which the 500 here absorbs.
	constexpr uint16_t padding      = 12;
	constexpr uint16_t headlineY    = 8;
	constexpr uint16_t headlineSize = 22;
	constexpr uint16_t graphY       = 38;
	constexpr uint16_t graphHeight  = 40;
	constexpr uint16_t bodyY        = graphY + graphHeight + 10;
	constexpr uint16_t bodySize     = 17;
	constexpr uint16_t bodyStep     = 22;
	// The section sits below the numbers and is set larger, because it is the one
	// line worth finding without reading.
	constexpr uint16_t sectionSize  = 20;
	constexpr uint16_t sectionGap   = 8;

	const uint16_t overlayWidth  = detailed ? 500 : 170;
	const uint16_t sectionY = static_cast<uint16_t>(bodyY + PERF_BODY_LINES * bodyStep + sectionGap);
	const uint16_t overlayHeight =
	    detailed ? static_cast<uint16_t>(sectionY + sectionSize + 10) : 44;

	if (fps_overlay_text.empty())
		fps_overlay_text = "FPS --.-";

	if (!fps_overlay_gpu || fps_overlay_gpu->w != overlayWidth || fps_overlay_gpu->h != overlayHeight) {
		if (fps_overlay_gpu)
			gpu.freeImage(fps_overlay_gpu);
		fps_overlay_gpu = gpu.createImage(overlayWidth, overlayHeight, 4);
		GPU_GetTarget(fps_overlay_gpu);
		fps_overlay_dirty = true;
	}

	if (fps_overlay_dirty) {
		auto *target = GPU_GetTarget(fps_overlay_gpu);

		// Opaque, so the panel can go over every frame without the scene under it
		// being composed again. A translucent one needed its whole rect composed
		// under it each frame, which widened a waiting page's small arrow redraw to
		// most of the screen and so inflated the very load the counter reports.
		// The rect covers the image, so this fill also clears the previous reading.
		SDL_Color background{0, 0, 0, 255};
		GPU_Rect backgroundRect{0, 0, static_cast<float>(overlayWidth), static_cast<float>(overlayHeight)};
		GPU_RectangleFilled2(target, backgroundRect, background);

		Fontinfo font      = sentence_font;
		font.reset();
		font.borderPadding = 2;

		// A counter whose columns shift about as the digits change is hard to read
		// at a glance, so take the host's monospace face when there is one.
		//
		// Font 0 when there is not. That is the game's default.ttf, and in Umineko
		// it happens to serve: Sazanami Gothic's halfwidth Latin is fixed width
		// even though the face as a whole is not. See loadMonospaceFont.
		//
		// preset_id is cleared because a preset override would otherwise redirect
		// the slot back to a game font.
		const bool monospace = fonts.monospaceLoaded;

		auto &style              = font.changeStyle();
		style.font_number        = monospace ? FontsController::MonospaceSlot : 0;
		style.preset_id          = -1;
		style.color              = {0xff, 0xff, 0xff};
		style.is_gradient        = false;
		style.is_centered        = false;
		style.is_fitted          = false;
		// The monospace face has no bold companion, and asking for one only sends
		// Font::setBold down the alias path. The border already carries the contrast.
		style.is_bold            = !monospace;
		style.is_italic          = false;
		style.is_shadow          = false;
		style.shadow_distance[0] = 0;
		style.shadow_distance[1] = 0;
		style.is_border          = true;
		style.border_width       = 40;
		style.border_color       = {0, 0, 0};
		style.character_spacing  = 0;
		style.no_break           = true;
		style.wrap_limit         = overlayWidth * 4;

		RenderRect clip{0, 0, static_cast<float>(overlayWidth), static_cast<float>(overlayHeight)};

		// renderToTarget takes its own copy of the Fontinfo, so each line is laid
		// out independently and placing them is just a matter of the y origin.
		auto drawLine = [&](const std::string &text, int y, int size) {
			if (text.empty())
				return;
			font.top_xy[0]    = padding;
			font.top_xy[1]    = y;
			style.font_size   = size;
			style.line_height = size + 6;
			dlgCtrl.renderToTarget(target, &clip, const_cast<char *>(text.c_str()), &font, false,
			                       FIT_MODE::FIT_BOTH);
		};

		drawLine(fps_overlay_text, detailed ? headlineY : 7, detailed ? headlineSize : 24);

		if (detailed) {
			// Frame time history. Full scale is twice the target frame time, so the
			// midline is the frame budget and a bar above it is a frame that missed.
			const float graphX     = padding;
			const float graphWidth = static_cast<float>(overlayWidth - 2 * padding);
			GPU_RectangleFilled2(target, GPU_Rect{graphX, static_cast<float>(graphY), graphWidth,
			                                      static_cast<float>(graphHeight)},
			                     SDL_Color{16, 16, 16, 210});

			const double targetMs = 1000.0 / std::max(1.0f, effectiveRefreshRate());
			if (!fps_overlay_white_gpu) {
				// The bars sample this one white texel; their colours are on the vertices.
				fps_overlay_white_gpu = gpu.createImage(1, 1, 4);
				if (fps_overlay_white_gpu)
					GPU_RectangleFilled2(GPU_GetTarget(fps_overlay_white_gpu), GPU_Rect{0, 0, 1, 1},
					                     SDL_Color{255, 255, 255, 255});
			}
			if (fps_overlay_white_gpu) {
				std::vector<GPU_TriangleBatchVertex> vertices;
				std::vector<uint16_t> indices;
				PerfGraph::appendBars(vertices, indices, perfOverlay.filled(), PERF_HISTORY_SAMPLES,
				                      [](size_t i) { return static_cast<double>(perfOverlay.sampleAt(i)); },
				                      targetMs, graphX, static_cast<float>(graphY), graphWidth,
				                      static_cast<float>(graphHeight));
				// Written over the graph's background, not blended, as the solid rectangles were.
				GPU_SetBlending(fps_overlay_white_gpu, false);
				GPU_TriangleBatchRGBA(fps_overlay_white_gpu, target, static_cast<unsigned short>(vertices.size()),
				                      vertices.data(), static_cast<unsigned int>(indices.size()), indices.data());
			}

			// The budget line, so a frame that overran is visible without reading numbers.
			GPU_RectangleFilled2(target,
			                     GPU_Rect{graphX, static_cast<float>(graphY + graphHeight / 2), graphWidth, 1.0f},
			                     SDL_Color{255, 255, 255, 90});

			for (size_t i = 0; i < PERF_BODY_LINES; ++i)
				drawLine(perfOverlay.bodyLines[i], bodyY + static_cast<int>(i) * bodyStep, bodySize);

			// Coloured, so the section reads at a glance rather than being one more
			// row of text. The colour is restored afterwards in case anything else
			// is ever drawn from this Fontinfo.
			if (!perfOverlay.sectionLabel.empty()) {
				const uchar3 previous = style.color;
				style.color           = perfOverlay.sectionColor;
				drawLine(perfOverlay.sectionLabel, sectionY, sectionSize);
				style.color = previous;
			}
		}

		fps_overlay_dirty = false;
	}

	// It replaces what is under it, so drawing it over itself again every frame changes nothing.
	GPU_SetBlending(fps_overlay_gpu, false);
	gpu.copyGPUImage(fps_overlay_gpu, nullptr, nullptr, screen_target, FPS_OVERLAY_X, FPS_OVERLAY_Y);
	GPU_SetBlending(fps_overlay_gpu, true);
	screenChanged = true;
}

uint64_t ONScripter::nextUpdateNanos() {
	WorkSchedule schedule;
	if (effect_current || save_load_overlay_active || request_video_shutdown ||
	    video_skip_mode != VideoSkip::NotPlaying || dynamicProperties.hasPending() ||
	    camera.isMoving() || camera.has_moved || warpAmplitude != 0 ||
	    onionAlphaFactor != 0 || onionAlphaCooldown != 0 || dlgCtrl.hasRenderingWork() ||
	    !before_dirty_rect_scene.isEmpty() || !before_dirty_rect_hud.isEmpty() ||
	    constant_refresh_mode != REFRESH_NONE_MODE || screenChanged || (presentPending && should_flip) ||
	    (skip_mode & (SKIP_NORMAL | SKIP_TO_WAIT | SKIP_SUPERSKIP)) || keyState.ctrl ||
	    fps_overlay_refresh_required || joyCtrl.needsPolling())
		return 0;
	for (const auto &ss : spritesets)
		if (ss.second.warpAmplitude != 0)
			return 0;
	{
		Lock lock(&registeredCRActions);
		for (const auto &action : registeredCRActions)
			schedule.requireAfter(action->terminated ? 0 : action->nextUpdateNanos());
	}
	schedule.requireAfter(nextAnimationUpdateNanos());
	if (fps_overlay_visible || show_fps_counter)
		schedule.requireAfter(FPS_DISPLAY_UPDATE_INTERVAL_NS);
	if (allow_rendering) {
		if (gpu.hasScheduledJobs())
			schedule.requireAfter(0);
		for (const auto &entry : imageAssets.pending)
			if (!entry.second->claimed && entry.second->ready())
				schedule.requireAfter(16 * NANOS_PER_MILLISECOND);
	}
	if (cursorAutoHide && cursorVisible) {
		const uint32_t elapsed = static_cast<uint32_t>(SDL_GetTicks()) - lastCursorMove;
		schedule.requireAfter((elapsed >= 5000 ? 0 : 5000 - elapsed) * NANOS_PER_MILLISECOND);
	}
	return schedule.delay(WorkSchedule::Never);
}

void ONScripter::waitForPendingWork(uint64_t maximumNanos) {
	const auto observed = mainThreadWork.snapshot();
	if (eventsArrived.load(std::memory_order_acquire) || !localEventQueue.empty() ||
	    dlgCtrl.wantsControl() || exitCode.load(std::memory_order_relaxed) != ExitType::None)
		return;
	// The next normal update already advances one frame. Sleep only the extra
	// time, then carry the actual elapsed time into that update exactly once.
	const uint64_t next = nextUpdateNanos();
	if (next <= current_frame_nanos)
		return;
	const uint64_t start = WorkSchedule::now();
	const uint64_t deadline = start + std::min(next - current_frame_nanos, maximumNanos);
	while (WorkSchedule::now() < deadline) {
		uint64_t until   = deadline;
		bool wakeOnInput = false;
#ifndef DROID
		// Native window messages must still be pumped on the video thread.
		// Only this cheap input service runs here; scene work stays asleep.
		pumpEvents();
		// Where a message also ends the wait (Windows) it runs to the deadline, and the next pass
		// pumps what ended it. A gamepad is read only by the pump, so with one connected the wait
		// still ends every 8 ms, while keys and the mouse keep waking it at once.
		wakeOnInput = mainThreadWork.inputWakes();
		if (!wakeOnInput || SDL_HasJoystick())
			until = std::min(deadline, WorkSchedule::now() + EVENT_QUEUE_IDLE_WAIT_MS * NANOS_PER_MILLISECOND);
#endif
		if (mainThreadWork.waitUntil(observed, until, wakeOnInput)) {
			idleWokeEarly = true;
			break;
		}
	}
	const uint64_t elapsed = WorkSchedule::now() - start;
	idle_game_state_advance_nanos += elapsed;
	if (framePacingTelemetryEnabled()) {
		++framePacingTelemetry.idleWaits;
		framePacingTelemetry.idleNanos += elapsed;
	}
}

// Turns OS input into SDL events, on the main thread. SDL_PollEvent(nullptr) would also
// leave a poll sentinel in the queue and skip the pump while an older one is still there.
void ONScripter::pumpEvents() {
	SDL_PumpEvents();
	// The watch woke the event worker before each add, so it may have looked too early.
	// This wake comes after the adds, and also covers an event another thread added since its last look.
	if (SDL_HasEvents(SDL_FIRSTEVENT, SDL_LASTEVENT))
		eventWorkerWork.notify();
}

void ONScripter::waitForAsync(const std::function<bool()> &ready) {
	// Some completion checks consume a semaphore. Keep the result if the
	// worker finishes while the event loop is servicing a frame.
	bool completed = false;
	const std::function<bool()> completion = [&] { return completed || (completed = ready()); };
	uint64_t serviceAt = WorkSchedule::now() + 5 * NANOS_PER_MILLISECOND;
	for (;;) {
		const auto observed = mainThreadWork.snapshot();
		if (completion())
			return;
		// Keep servicing animation and input during a long load. Short loads
		// wake this wait directly, with no millisecond polling loop.
		if (WorkSchedule::now() >= serviceAt) {
			waitEvent(0, true, completion);
			serviceAt = WorkSchedule::now() + 5 * NANOS_PER_MILLISECOND;
		} else {
			mainThreadWork.waitUntil(observed, serviceAt);
		}
	}
}

void ONScripter::waitEvent(int count, bool nopPreferred, const std::function<bool()> &asyncComplete) {
	//sendToLog(LogLevel::Info, "----waitEventSub(%i)\n", count);
	static unsigned int lastExitTime   = 0;
	unsigned int externalTimeThreshold = 5; // for instance

	unsigned int thisCallTime = SDL_GetTicks();
	if (!(skip_mode & SKIP_SUPERSKIP) && lastExitTime) {
		if (nopPreferred && thisCallTime - lastExitTime < externalTimeThreshold) {
			return;
		}
	}

	bool timerBreakout = count >= 0;
	//TODO: remove me, when done with constant_refresh
	static int nested_calls = 0;
	nested_calls++;

	if (nested_calls != 1) {
		errorAndExit("You are completely mad to use SDL_Events like that");
	}

	static float active_fps_rate       = 0.0f;
	static unsigned int last_fps_probe = 0;
	static FPSTimeGenerator *fps_timer = nullptr;
	static uint64_t accumulatedOvershootNanos = 0;
	static uint64_t lastFlipTimeNanos         = 0;
	static uint64_t frameTailEstimateNanos    = 0;

	if (!fps_timer || thisCallTime - last_fps_probe >= 1000) {
		float detected_fps = effectiveRefreshRate();
		float fps_diff = detected_fps - active_fps_rate;
		if (fps_diff < 0.0f)
			fps_diff = -fps_diff;
		if (!fps_timer || fps_diff > 0.01f) {
			delete fps_timer;
			fps_timer       = new FPSTimeGenerator(detected_fps);
			active_fps_rate = detected_fps;
			accumulatedOvershootNanos = 0;
			lastFlipTimeNanos         = 0;
			frameTailEstimateNanos    = 0;
		}
		last_fps_probe = thisCallTime;
	}
	auto fps = fps_timer;

	unsigned int ticks = thisCallTime; // SDL_GetTicks()
	uint64_t thisCallTimeNanos = highResolutionTicksNanos();
	bool resetFramePacing      = lastFlipTimeNanos == 0 || thisCallTimeNanos - lastFlipTimeNanos > STALE_FRAME_BASELINE_NS;

	do {
#if !defined(DROID) && !defined(IOS)
		// A minimized or hidden window shows nothing, so the loop idles the way
		// the mobile background does instead of running at the display rate.
		// The slept time still reaches the game clock below.
		{
			static bool windowHidden = false;
			const bool hidden = window.sdlWindow() &&
			                    (SDL_GetWindowFlags(window.sdlWindow()) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED));
			if (hidden != windowHidden) {
				windowHidden = hidden;
				if (hidden)
					sendToLog(LogLevel::Info, "window hidden: frame loop at %u Hz\n", 1000 / BACKGROUND_IDLE_MS);
				else
					sendToLog(LogLevel::Info, "window visible: frame loop at full rate\n");
			}
			if (hidden) {
				const auto wake           = mainThreadWork.snapshot();
				const uint64_t sleepStart = highResolutionTicksNanos();
				mainThreadWork.waitUntil(wake, WorkSchedule::now() + BACKGROUND_IDLE_MS * NANOS_PER_MILLISECOND);
				idle_game_state_advance_nanos += highResolutionTicksNanos() - sleepStart;
			}
		}
#endif
		const uint64_t idleAdvance = idle_game_state_advance_nanos;
		idle_game_state_advance_nanos = 0;
		if (idleAdvance) {
			thisCallTimeNanos = highResolutionTicksNanos();
			resetFramePacing = true;
		}
#if defined(DROID) || defined(IOS)
		// Android has the surface, so nothing drawn from here can be seen.
		// (iOS likewise, from the moment the app leaves the screen.)
		//
		// This has to be tested inside the loop, not once on the way in: the
		// idle wait for a click is the count < 0 case, which never returns, and
		// that is exactly when the player switches away. The flag comes from the
		// lifecycle watch because the queued SDL_APP_WILLENTERBACKGROUND that
		// used to clear allow_rendering never arrives -- SDL blocks the thread
		// that would pump it, so the engine kept rendering the scene at the
		// panel's refresh rate for an invisible window until Android killed it
		// for burning CPU while cached.
		//
		// allow_rendering is restored by the resume block further down, which
		// already forces the repaint the returning surface needs.
		const auto backgroundWake = mainThreadWork.snapshot();
		if (droidInBackground.load(std::memory_order_acquire)) {
			allow_rendering = false;
			mainThreadWork.waitUntil(backgroundWake, WorkSchedule::now() + BACKGROUND_IDLE_MS * NANOS_PER_MILLISECOND);
		}

		// Android asks for memory back on its own schedule, including as the
		// app leaves the screen. This is the only thread that may free GPU
		// objects, so the watch only raises the request and it is served here.
		if (droidTrimRequested.exchange(false, std::memory_order_acq_rel))
			droidTrimMemory();
#endif

		// Both consumers want this per frame: Java reads it whenever a finger
		// goes down, and the panel needs to see the waits rather than the gaps
		// between them. It is only a handful of branches.
		if (perf_overlay_enabled || ONS_DROID_PUBLISHES_INPUT_CONTEXT) {
			const int context = currentInputContext();
#if defined(DROID) || defined(IOS)
			androidInputContext.store(context, std::memory_order_release);
#endif
			if (perf_overlay_enabled)
				perfNoteSection(context, highResolutionTicksNanos());
		}

		// The game moves on its own with no one touching the screen: keep the display awake.
		// SDL calls this the screen saver; on iOS it is the auto-lock (UIKit wants this main thread).
		// A video counts while its layer plays: video_skip_mode stays set after a skippable one ends.
		auto videoLayer         = getLayer<MediaLayer>(video_layer, false);
		const bool videoPlaying = videoLayer && videoLayer->isPlaying(false);
		if (const bool keepAwake = automode_flag || (skip_mode & (SKIP_NORMAL | SKIP_TO_WAIT | SKIP_SUPERSKIP)) || videoPlaying;
		    keepAwake != displayKeptAwake) {
			displayKeptAwake = keepAwake;
			if (keepAwake)
				SDL_DisableScreenSaver();
			else
				SDL_EnableScreenSaver();
			sendToLog(LogLevel::Info, "screensaver enabled=%d (auto %d skip 0x%x video %d)\n", SDL_ScreenSaverEnabled() ? 1 : 0,
			          automode_flag ? 1 : 0, skip_mode & (SKIP_NORMAL | SKIP_TO_WAIT | SKIP_SUPERSKIP), videoPlaying ? 1 : 0);
		}
		uint64_t framesOvershoot = 0;
		uint64_t nanosPerFrame   = fps->nanosPerFrame();
		current_frame_nanos = nanosPerFrame;
		uint64_t timeThisFrame{nanosPerFrame};
		uint64_t waitThisFrame{timeThisFrame};
		const bool collectFramePacingTelemetry = framePacingTelemetryEnabled();
		const uint64_t maxTailCompensation = std::min(timeThisFrame / 2, MAX_FRAME_TAIL_COMPENSATION_NS);
		const uint64_t tailCompensation    = std::min(frameTailEstimateNanos, maxTailCompensation);
		if (tailCompensation < waitThisFrame)
			waitThisFrame -= tailCompensation;
		if (collectFramePacingTelemetry) {
			framePacingTelemetry.targetFrameNanos = timeThisFrame;
			framePacingTelemetry.waitTargetNanos  = waitThisFrame;
		}
		// Woken early by input or finished work: this frame is due now, not a whole period after the wake,
		// so it moves the game by the idle time alone; the period it does not wait must not count.
		const bool wokeEarly = resetFramePacing && idleWokeEarly;
		if (resetFramePacing) {
			accumulatedOvershootNanos = 0;
			lastFlipTimeNanos         = wokeEarly ? thisCallTimeNanos - nanosPerFrame : thisCallTimeNanos;
			frameTailEstimateNanos    = 0;
			resetFramePacing          = false;
			idleWokeEarly             = false;
		}
		while (accumulatedOvershootNanos > timeThisFrame) {
			// must skip this frame :(
			accumulatedOvershootNanos -= timeThisFrame;
			framesOvershoot++;
		}
		// Recover sub-frame sleep overshoot on the next deadline as well. A
		// blocking timer need not be exact to maintain the requested frame rate.
		const uint64_t recoveredNanos = std::min(accumulatedOvershootNanos, waitThisFrame);
		accumulatedOvershootNanos -= recoveredNanos;
		waitThisFrame -= recoveredNanos;
		const uint64_t targetThisFrame = timeThisFrame - recoveredNanos;
		if (collectFramePacingTelemetry)
			framePacingTelemetry.waitTargetNanos = waitThisFrame;

		const uint64_t gameAdvanceNanos = nanosPerFrame * (framesOvershoot + (wokeEarly ? 0 : 1)) + idleAdvance;
		advanceGameState(gameAdvanceNanos);
		if (save_load_overlay_active) {
			stepSaveLoadOverlay();
		} else if (allow_rendering) {
			constantRefresh();
		}
		handleSDLEvents();
		const bool released = std::exchange(actionsReleasedByInput, false);
		joyCtrl.handleUsbEvents();
		mainThreadDowntimeProcessing(true); // we must unfortunately call it at least once (and don't care whether it did anything, ignore return value)

		if (request_video_shutdown) {
			auto vidLayer = getLayer<MediaLayer>(video_layer);
			if (vidLayer && vidLayer->isPlaying(true)) {
				if (vidLayer->stopPlayback(MediaLayer::FinishMode::Normal)) {
					request_video_shutdown = false;
				}
			} else {
				request_video_shutdown = false;
			}
		}

		if (allow_rendering && !save_load_overlay_active && !(skip_mode & SKIP_SUPERSKIP) && !deferredLoadingEnabled) {
			if (PerfGraph::recomposeRect(fps_overlay_refresh_required, fps_overlay_visible)) {
				// Taking the counter down: compose its rect again, even if something was composed this frame.
				// constantRefresh ran before handleSDLEvents applied the toggle, so its composite left the panel in.
				RenderRect overlayRect = fpsOverlayRect();
				if (overlayRect.w > 0)
					flushDirect(overlayRect, overlayRect, refreshMode() | CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE);
			}

			if (cursor_gpu) {
				int x, y;
				onsGetMouseState(&x, &y);
				gpu.copyGPUImage(cursor_gpu, nullptr, nullptr, screen_target, x, y);
			}

			drawFpsOverlay();

			GPU_FlushBlitBuffer();
		}

		if (cursorAutoHide && cursorVisible && ticksNow - lastCursorMove >= 5000) {
			cursorState(false);
		}

		// Optional uploads may use a small slice of spare frame time. Once the
		// slice is spent, or the queues are empty, park until work or the frame
		// deadline arrives. There is deliberately no busy-spin precision tail.
		const uint64_t workBudgetEnd = highResolutionTicksNanos() + 2 * NANOS_PER_MILLISECOND;
		while (true) {
			const auto observed = mainThreadWork.snapshot();
			ticksNow = SDL_GetTicks();
			// Input released the wait the script is blocked on: present this frame now and let the script run.
			if (released && count == 0 && (scriptExecutionPermitted() || dlgCtrl.wantsControl()))
				break;
			// An image/sound waiter needs frame service, but must resume as soon
			// as its worker finishes instead of sleeping out the remaining frame.
			if (asyncComplete && asyncComplete())
				break;
			uint64_t ticksNowNanos = highResolutionTicksNanos();
			uint64_t frameElapsed  = ticksNowNanos - lastFlipTimeNanos;
			if (frameElapsed >= waitThisFrame)
				break;
			// We don't want to be precise in SSKIP mode
			if (skip_mode & SKIP_SUPERSKIP)
				break;
			// we still have time, do some downtime processing
			bool processed = ticksNowNanos < workBudgetEnd && mainThreadDowntimeProcessing(false);
			if (collectFramePacingTelemetry) {
				++framePacingTelemetry.downtimePolls;
				if (processed)
					++framePacingTelemetry.downtimeWorkPolls;
			}
			if (!processed) {
				if (collectFramePacingTelemetry)
					++framePacingTelemetry.preciseSleepCalls;
				mainThreadWork.waitUntil(observed, lastFlipTimeNanos + waitThisFrame);
			}
		}

		const uint64_t frameTailStartNanos = highResolutionTicksNanos();

#if defined(DROID)
		// A resize event is not the only way the canvas and the surface can end
		// up disagreeing. At startup the window can still be settling after the
		// first geometry sample, with no later resize event to react to. The
		// renderer notices the mismatch directly and it is corrected here.
		if (GPU_TakeSurfaceGeometryStale()) {
			window.applySurfaceGeometry();
			droidResumeRedraw.store(true, std::memory_order_release);
		}
#endif
#if defined(DROID) || defined(IOS)
		if (droidResumeRedraw.exchange(false, std::memory_order_acq_rel)) {
			// Android handed back a fresh surface. The scene itself did not
			// change, so without forcing one frame nothing would ever be
			// presented: the screen stays black while audio keeps playing.
			allow_rendering = true;
			markRetainedRainSceneStaticDirty();
			before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
			fullCompositeRequired = true;
			screenChanged = true;
		}
#endif

		if (allow_rendering && !save_load_overlay_active && !(skip_mode & SKIP_SUPERSKIP) && !deferredLoadingEnabled) {
			if (cursor)
				SDL_SetCursor(nullptr);
			if ((screenChanged || presentPending) && !window.getFullscreenFix() && should_flip) {
				// screen_target is kept either way: the next composite starts from this frame.
				presentPending = !GPU_Flip(screen_target);
				if (presentPending)
					++framePacingTelemetry.droppedFlips;
				else
					++framePacingTelemetry.presentedFrames;
				screenChanged = false;
				fps_overlay_refresh_required = false;
			} else {
				// We didn't update, assume screenChanged to be false
				screenChanged = false;
			}
		}

#ifndef DROID
		// We still must invoke this on many platforms to prevent "not responding" issues.
		// On droid it is not necessary and it additionally breaks background app handling in Android_PumpEvents
		pumpEvents();
#endif

		//sendToLog(LogLevel::Info,"  flipped -- aimed for %i ms, took %i ms\n", constant_refresh_interval, ticksNow - lastFlipTime);
		const uint64_t frameEndNanos  = highResolutionTicksNanos();
		const uint64_t iterationNanos = frameEndNanos >= lastFlipTimeNanos ? frameEndNanos - lastFlipTimeNanos : 0;
		// The whole frame counts, present included: a display slower than the
		// target (vsync, nextDrawable) must not slow the game clock down with it.
		if (iterationNanos > targetThisFrame) {
			accumulatedOvershootNanos += iterationNanos - targetThisFrame;
			if (collectFramePacingTelemetry) {
				++framePacingTelemetry.overshootFrames;
				framePacingTelemetry.overshootNanos += iterationNanos - targetThisFrame;
			}
		} else if (collectFramePacingTelemetry && iterationNanos < targetThisFrame && !(skip_mode & SKIP_SUPERSKIP)) {
			// Still advanced a whole frame: the game clock runs ahead by this much.
			++framePacingTelemetry.undershootFrames;
			framePacingTelemetry.undershootNanos += targetThisFrame - iterationNanos;
		}
		// A woken-early frame's lastFlipTimeNanos sits one period before the wake: that period never passed.
		const uint64_t frameNanos = iterationNanos + idleAdvance - (wokeEarly ? std::min(iterationNanos, nanosPerFrame) : 0);
		if (collectFramePacingTelemetry && frameEndNanos >= lastFlipTimeNanos) {
			// Superskip runs the game ahead of real time on purpose, so its frames
			// stay out of the pacing figures and game_time_ratio.
			if (skip_mode & SKIP_SUPERSKIP) {
				++framePacingTelemetry.superskipFrames;
			} else {
				++framePacingTelemetry.frames;
				framePacingTelemetry.totalFrameNanos += frameNanos;
				framePacingTelemetry.gameNanos += gameAdvanceNanos;
				framePacingTelemetry.maxFrameNanos = std::max(framePacingTelemetry.maxFrameNanos, frameNanos);
			}
		}

		if ((show_fps_counter || fps_overlay_visible) && !(skip_mode & SKIP_SUPERSKIP) && frameNanos > 0) {
			static std::deque<double> ticksList;
			static uint64_t lastTitleUpdateNanos = 0;
			// Display FPS from the same completed-frame interval used by pacing telemetry.
			double elapsedMillis = static_cast<double>(frameNanos) / NANOS_PER_MILLISECOND;
			ticksList.push_front(elapsedMillis);
			if (ticksList.size() > 30)
				ticksList.pop_back();
			double av = std::accumulate(ticksList.begin(), ticksList.end(), 0.0) / ticksList.size();
			if (collectFramePacingTelemetry) {
				++framePacingTelemetry.fpsDisplaySamples;
				framePacingTelemetry.fpsDisplayTotalFrameNanos += frameNanos;
				framePacingTelemetry.fpsDisplayMaxFrameNanos = std::max(framePacingTelemetry.fpsDisplayMaxFrameNanos, frameNanos);
				framePacingTelemetry.lastFpsDisplayFrameMs = av;
				framePacingTelemetry.lastFpsDisplayValue   = 1000.0 / av;
				if (framePacingTelemetry.minFpsDisplayValue == 0.0 ||
				    framePacingTelemetry.lastFpsDisplayValue < framePacingTelemetry.minFpsDisplayValue)
					framePacingTelemetry.minFpsDisplayValue = framePacingTelemetry.lastFpsDisplayValue;
				framePacingTelemetry.maxFpsDisplayValue = std::max(framePacingTelemetry.maxFpsDisplayValue,
				                                                   framePacingTelemetry.lastFpsDisplayValue);
			}
			if (fps_overlay_visible)
				updateFpsCounter(av, elapsedMillis);
			if (show_fps_counter && (lastTitleUpdateNanos == 0 || frameEndNanos - lastTitleUpdateNanos >= FPS_DISPLAY_UPDATE_INTERVAL_NS)) {
				char titlestring[512];
				std::snprintf(titlestring, sizeof(titlestring), "[Renderer: %s / TPF: %.3f ms / FPS: %.3f] %s%s",
				              gpu.current_renderer->name, av, 1000.0 / av, volume_on_flag ? "" : "[Sound: Off] ", wm_title_string);
				window.setTitle(titlestring);
				lastTitleUpdateNanos = frameEndNanos;
			}
		}
		if (!(skip_mode & SKIP_SUPERSKIP) && frameEndNanos >= frameTailStartNanos) {
			const uint64_t frameTailNanos = std::min(frameEndNanos - frameTailStartNanos, maxTailCompensation);
			if (frameTailEstimateNanos == 0)
				frameTailEstimateNanos = frameTailNanos;
			else
				frameTailEstimateNanos = (frameTailEstimateNanos * 7 + frameTailNanos) / 8;
		}
		lastFlipTimeNanos = frameEndNanos;
		if (asyncComplete && asyncComplete())
			break;

		//printClock("(next iteration)");

		if (!endOfEventBatch) {
			// we were broken out prematurely by some condition we were waiting for, so we should return.
			if (count > 0) {
				dynamicProperties.advance(count); // advance the time we skipped
				dynamicProperties.apply();
			}
			break;
		}

		count -= (ticksNow - ticks);
		ticks = ticksNow;
		if (!timerBreakout) {
			waitForPendingWork(250 * NANOS_PER_MILLISECOND);
		} else if (count > 0) {
			const uint64_t remaining = static_cast<uint64_t>(count) * NANOS_PER_MILLISECOND;
			if (remaining > nanosPerFrame)
				waitForPendingWork(std::min(remaining - nanosPerFrame, 250 * NANOS_PER_MILLISECOND));
		}
		//sendToLog(LogLevel::Info,"  next iteration\n");
	} while (count > 0 || !timerBreakout); // if we are told not to break out by timer, this is an infinite loop
	//sendToLog(LogLevel::Info, "-----------------\n");
	nested_calls--;

	lastExitTime = SDL_GetTicks();

	// New process --
	// ConstantUpdate
	// ConstantRefresh
	// Process current events (if we are provided with a timer don't leave the function after flipping, instead return to step 1)
	// Wait until n ms since last flip (interleave loading). Or -- do some loading, then wait for vsync (if we decide to use that?)
	// Flip
	// Return -- here we assume that we are not going to be gone long but that isn't respected atm
	// need to check in during label execute and this fn return back if we've not been gone long
}

void ONScripter::trapHandler() {
	// End video if we are allowed to skip
	if (video_skip_mode == VideoSkip::Normal) {
		request_video_shutdown = true;
		// Script is responsible for handling trap-based exits
	} else if (video_skip_mode == VideoSkip::Trap) {
		video_skip_mode = VideoSkip::NotPlaying;
	}

	stopCursorAnimation(clickstr_state);
	setCurrentLabel(lrTrap.dest);
	lrTrap = LRTrap();
}

/* **************************************** *
 * Event handlers
 * **************************************** */
bool ONScripter::beginScrollableScrollbarDrag(int x, int y) {
	for (int i = MAX_SPRITE_NUM - 1; i >= 0; --i) {
		AnimationInfo &ai                 = sprite_info[i];
		AnimationInfo::ScrollableInfo &si = ai.scrollableInfo;
		if (!ai.visible || !ai.exists || !si.isSpecialScrollable || !si.respondsToMouseOver || !si.scrollbar)
			continue;
		if (si.totalHeight <= ai.scrollable.h || si.scrollbarHeight <= 0)
			continue;

		AnimationInfo *scrollbar = si.scrollbar;
		if (!scrollbar->visible || !scrollbar->exists)
			continue;
		if (x < scrollbar->pos.x || x >= scrollbar->pos.x + scrollbar->pos.w ||
		    y < scrollbar->pos.y || y >= scrollbar->pos.y + scrollbar->pos.h)
			continue;

		scrollbarDragState.scrollableSprite = i;
		scrollbarDragState.grabOffsetY      = y - scrollbar->pos.y;
		return true;
	}

	return false;
}

bool ONScripter::updateScrollableScrollbarDrag(int x, int y) {
	if (!scrollbarDragState.active())
		return false;

	if (scrollbarDragState.scrollableSprite < 0 || scrollbarDragState.scrollableSprite >= MAX_SPRITE_NUM) {
		endScrollableScrollbarDrag();
		return false;
	}

	AnimationInfo &ai                 = sprite_info[scrollbarDragState.scrollableSprite];
	AnimationInfo::ScrollableInfo &si = ai.scrollableInfo;
	if (!ai.visible || !ai.exists || !si.isSpecialScrollable || !si.scrollbar ||
	    si.totalHeight <= ai.scrollable.h || si.scrollbarHeight <= 0) {
		endScrollableScrollbarDrag();
		return false;
	}

	const int thumbY    = std::clamp(y - scrollbarDragState.grabOffsetY, si.scrollbarTop, si.scrollbarTop + si.scrollbarHeight);
	const int maxScroll = si.totalHeight - ai.scrollable.h;
	const int targetY   = ((thumbY - si.scrollbarTop) * maxScroll + si.scrollbarHeight / 2) / si.scrollbarHeight;

	dynamicProperties.addSpriteProperty(&ai, scrollbarDragState.scrollableSprite, false, true,
	                                    SPRITE_PROPERTY_SCROLLABLE_Y, targetY, 0, MOTION_EQUATION_LINEAR, true);
	si.snapType = AnimationInfo::ScrollSnap::NONE;
	mouseOverCheck(x, y, true);
	flush(refreshMode());
	return true;
}

void ONScripter::endScrollableScrollbarDrag() {
	scrollbarDragState = ScrollbarDragState();
}

/**
 * Which input context the script is waiting in.
 *
 * This replaced a scan of both sprite arrays looking for a visible scrollbar.
 * That worked, but it walked 2000 AnimationInfo of 880 bytes with the two fields
 * it wanted on different cache lines, and measured 81 us -- half a frame's
 * budget at 60 fps -- to answer a question that changes when somebody opens the
 * backlog. Asking the script instead costs a handful of predictable branches.
 */
int ONScripter::currentInputContext() const {
	int context = InputContextNone;
	if (gettab_flag)
		context |= InputContextNovel;
	if (getmclick_flag)
		context |= InputContextBacklog;
	if (getpageup_flag)
		context |= InputContextPaged;
	if (event_mode & WAIT_BUTTON_MODE)
		context |= InputContextMenu;
	if (event_mode & WAIT_TEXT_MODE)
		context |= InputContextText;
	if (event_mode != IDLE_EVENT_MODE)
		context |= InputContextBusy;
	return context;
}

#if defined(DROID)
/**
 * Reads that from Java. Package org.umineko_project.onscripter_ru, class
 * TouchInput -- the underscores in the package become _1 under JNI mangling.
 */
extern "C" JNIEXPORT jint JNICALL
Java_org_umineko_1project_onscripter_1ru_TouchInput_nativeInputContext(JNIEnv *, jclass) {
	return static_cast<jint>(ons.publishedInputContext());
}
#endif

bool ONScripter::mouseMoveEvent(SDL_MouseMotionEvent &event, EventProcessingState &state) {
	controlMode = ControlMode::Mouse;

	state.buttonState.x = event.x;
	state.buttonState.y = event.y;
	window.translateWindowToScriptCoords(state.buttonState.x, state.buttonState.y);

	if (event_mode & WAIT_BUTTON_MODE) {
		if (updateScrollableScrollbarDrag(state.buttonState.x, state.buttonState.y))
			return false;

		mouseOverCheck(state.buttonState.x, state.buttonState.y);
		if (getmouseover_flag && hoveringButton &&
		    (hoveredButtonNumber >= getmouseover_min) &&
		    (hoveredButtonNumber <= getmouseover_max)) {
			// Both NScripter and ONScripter do not distinguish mouse over from a click.
			// This is nonsense, so we add a magic value large enough (10000) to do so.
			// Since the buttons are normally expected to be within 1~999 range and negative ones are
			// usually reserved for hardware keys, this sounds like a reasonable solution.
			state.buttonState.set(10000 + hoveredButtonNumber);
			playClickVoice();
			stopCursorAnimation(clickstr_state);
			return true;
		}
		if (btnarea_flag &&
		    (((btnarea_pos < 0) && (event.y > -btnarea_pos)) ||
		     ((btnarea_pos > 0) && (event.y < btnarea_pos)))) {
			state.buttonState.set(-4);
			playClickVoice();
			stopCursorAnimation(clickstr_state);
			return true;
		}
	}
	return false;
}

bool ONScripter::mouseButtonDecision(EventProcessingState &state, bool left, bool right, bool middle, bool up, bool down) {
	auto rclick = [&](EventProcessingState &state) {
		if ((rmode_flag && (event_mode & WAIT_TEXT_MODE)) ||
		    (event_mode & (WAIT_BUTTON_MODE | WAIT_RCLICK_MODE))) {
			state.buttonState.set(-1);
			for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
				AnimationInfo *ai = &sprite_info[i];
				if (!ai->exists)
					continue;
				if (ai->scrollableInfo.isSpecialScrollable && ai->scrollableInfo.respondsToClick && ai->scrollableInfo.mouseCursorIsOverHoveredElement) {
					state.buttonState.set(-81);
					break;
				}
			}
			return true;
		}
		return false;
	};

	auto lclick = [&](EventProcessingState &state, bool down) {
		if (hoveringButton) {
			state.buttonState.set(hoveredButtonNumber);
		} else {
			state.buttonState.set(0);
			for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
				AnimationInfo *ai = &sprite_info[i];
				if (!ai->exists)
					continue;
				if (ai->scrollableInfo.isSpecialScrollable && ai->scrollableInfo.respondsToClick && ai->scrollableInfo.mouseCursorIsOverHoveredElement) {
					state.buttonState.set(-80);
					break;
				}
			}
		}
		if (event_mode & WAIT_TEXTOUT_MODE && skip_enabled) {
			state.skipMode |= (SKIP_TO_WAIT | SKIP_TO_EOL);
			// script cannot detect _TO_WAIT or _TO_EOL using isskip etc -- at best TO_EOP page,
			// so from script POV this is not a change in its state, so, no eventCallbackRequired here
		}
		skip_effect = true;
		if (video_skip_mode == VideoSkip::Normal) {
			request_video_shutdown = true;
		}
		if (down)
			state.buttonState.down_flag = true;

		if (state.buttonState.valid_flag && (event_mode & WAIT_INPUT_MODE) && WaitVoiceAction::isCurrent(state.handler)) {
			currentAction(state.handler)->terminate();
		}

		return true;
	};

	auto mclick = [&](EventProcessingState &state, bool down) {
		if (!getmclick_flag)
			return false;
		state.buttonState.set(-70);
		if (down)
			state.buttonState.down_flag = true;
		return true;
	};

	return (right && up && rclick(state)) || //right-click
	       (left && lclick(state, down)) ||  //left-click
	       (middle && mclick(state, down));  //middle-click
}

bool ONScripter::checkClearAutomode(EventProcessingState &state, bool up) {
	//any mousepress clears automode, on the release
	if (up) {
		sendToLog(LogLevel::Info, "automode cleared by input\n");
		addToPostponedEventChanges([this]() { eventCallbackRequired = true; automode_flag = false; });
		if (getskipoff_flag && (event_mode & WAIT_BUTTON_MODE)) {
			state.buttonState.set(-61);
			return true;
		}
	}
	return false;
}

bool ONScripter::checkClearTrap(bool left, bool right) {
	if (lrTrap.enabled) {
		//trap that mouseclick!
		if ((right && lrTrap.right) || (left && lrTrap.left)) {

			addToPostponedEventChanges("trapHandler", [this]() { trapHandler(); });

			/* This one might have returned us during waitCommand, so it needs to signal now as well */
			if (event_mode & WAIT_WAIT_MODE) {
				for (const auto &a : fetchConstantRefreshActions<WaitAction>()) a->terminate();
			}
			if (event_mode & WAIT_DELAY_MODE) {
				for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
			}

			return true;
		}
	}
	return false;
}

bool ONScripter::checkClearSkip(EventProcessingState &state) {
	if (getskipoff_flag && (state.skipMode & SKIP_NORMAL) && (event_mode & WAIT_BUTTON_MODE)) {
		eventCallbackRequired = true;
		state.skipMode &= ~SKIP_NORMAL;
		state.buttonState.set(-60);
		return true;
	}

	if (state.skipMode & SKIP_NORMAL)
		eventCallbackRequired = true;
	state.skipMode &= ~SKIP_NORMAL;
	return false;
}

bool ONScripter::checkClearVoice() {
	if (event_mode & (WAIT_INPUT_MODE | WAIT_BUTTON_MODE)) {
		addToPostponedEventChanges("play click voice", [this] { playClickVoice(); });
		addToPostponedEventChanges([this] { stopCursorAnimation(clickstr_state); });
		if (event_mode & WAIT_DELAY_MODE) {
			for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
		}
		return true;
	}

	return false;
}

// returns true if should break out of the event loop
bool ONScripter::mousePressEvent(SDL_MouseButtonEvent &event, EventProcessingState &state) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = SDL_NUM_SCANCODES;

	bool type_up    = event.type == SDL_MOUSEBUTTONUP;
	bool type_down  = event.type == SDL_MOUSEBUTTONDOWN;
	bool btn_left   = event.button == SDL_BUTTON_LEFT;
	bool btn_right  = event.button == SDL_BUTTON_RIGHT;
	bool btn_middle = event.button == SDL_BUTTON_MIDDLE;

	if (btn_left && type_up && scrollbarDragState.active()) {
		endScrollableScrollbarDrag();
		return false;
	}

	if (automode_flag)
		return checkClearAutomode(state, type_up);

	if (checkClearTrap(btn_left, btn_right))
		return true;

	state.buttonState.reset();
	state.buttonState.x = event.x;
	state.buttonState.y = event.y;
	window.translateWindowToScriptCoords(state.buttonState.x, state.buttonState.y);
	state.buttonState.down_flag = false;

	if (checkClearSkip(state))
		return true;

	if ((event_mode & WAIT_BUTTON_MODE) && btn_left) {
		if (type_down && beginScrollableScrollbarDrag(state.buttonState.x, state.buttonState.y))
			return false;
	}

	if (!mouseButtonDecision(state, btn_left, btn_right, btn_middle, type_up, type_down))
		return false;

	return checkClearVoice();
}

bool ONScripter::touchEvent(SDL_Event &event, EventProcessingState &state) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = SDL_NUM_SCANCODES;

	bool btn_left   = false;
	bool btn_right  = false;
	bool btn_middle = false;
	bool type_up    = event.type == SDL_FINGERUP || event.type == ONS_MULTIGESTURE_EVENT;
	bool type_down  = event.type == SDL_FINGERDOWN;
	float event_x = 0, event_y = 0;

	if (event.type == ONS_MULTIGESTURE_EVENT) {
#if defined(ONS_USE_SDL3)
		return false;
#else
		auto sendKeyEvent = [this](SDL_Scancode c) {
			SDL_Event k{};
			onsKeyboardScancode(k.key) = c;
			k.type                     = SDL_KEYUP;
			localEventQueue.emplace_front(k);
		};

		SDL_MultiGestureEvent &gesture = event.mgesture;

		//sendToLog(LogLevel::Error, "Multiguesture %d last %d, num %d (%f, %f)\n",
		//			event.common.timestamp, last_touchswipe_time,
		//			event.mgesture.numFingers, event.mgesture.dDist, event.mgesture.dTheta);

		// New movement
		if (last_touchswipe_time + MAX_TOUCH_SWIPE_TIMESPAN < gesture.timestamp) {
			last_touchswipe.x = gesture.x;
			last_touchswipe.y = gesture.y;
			last_touchswipe.w = last_touchswipe.h = 0;
			last_touchswipe_time                  = gesture.timestamp;
		}

		// We are applying the action, ignore the rest of the swipe
		if (last_touchswipe_time <= gesture.timestamp) {
			if (gesture.numFingers == 2) {
				SDL_MouseWheelEvent wheel{};
				wheel.type = SDL_MOUSEWHEEL;
				wheel.x    = 0;
				wheel.y    = (last_touchswipe.y - gesture.y) * touch_scroll_mul;
				return mouseScrollEvent(wheel, state);
			}
			if (gesture.numFingers == 3) {
				last_touchswipe.w = gesture.x - last_touchswipe.x; // w > 0 -> right
				last_touchswipe.h = gesture.y - last_touchswipe.y; // h > 0 -> down

				if (last_touchswipe.w > TOUCH_ACTION_THRESHOLD_X) { // right
					sendKeyEvent(ONS_SCANCODE_SKIP);
				} else if (last_touchswipe.w < -TOUCH_ACTION_THRESHOLD_X) { // left
					sendKeyEvent(SDL_SCANCODE_A);
				} else if (last_touchswipe.h > TOUCH_ACTION_THRESHOLD_Y) { // down
					sendKeyEvent(SDL_SCANCODE_TAB);
				} else if (last_touchswipe.h < -TOUCH_ACTION_THRESHOLD_Y) { // up
					sendKeyEvent(ONS_SCANCODE_MUTE);
				} else {
					return false;
				}

				// Ignore later events for some time
				last_touchswipe_time = gesture.timestamp + MAX_TOUCH_SWIPE_TIMESPAN;
			}
		}
		return false;
#endif
	}

	//sendToLog(LogLevel::Error, "Finger prevention %d %d (num %d)\n",
	//			last_touchswipe_time, event.tfinger.timestamp, onsTouchFingerId(event.tfinger));

#if defined(IOS)
	// The overlay's tap figure. SDL_PushEvent stamps the recogniser's events, so
	// this is how long the tap waited between the recogniser and here.
	if (event.type == SDL_FINGERUP)
		perfOverlay.tapAgeMs = static_cast<double>(SDL_GetTicksNS() - event.tfinger.timestamp) / 1e6;
#endif

	// Prevent extra clicks right after scrolling
	if (last_touchswipe_time + MAX_TOUCH_SWIPE_TIMESPAN >= event.tfinger.timestamp)
		return false;

	// fingerId contains grouped finger amount after tapping
	if (onsTouchFingerId(event.tfinger) == 1)
		btn_left = true;
	else if (onsTouchFingerId(event.tfinger) == 2)
		btn_right = true;
	else
		btn_middle = true;

#if defined(IOS)
	// The recogniser's clicks carry fractions of the window. Map them the way
	// the mouse is mapped, so the letterbox bars are taken off.
	int windowW = 0, windowH = 0;
	SDL_GetWindowSize(window.sdlWindow(), &windowW, &windowH);
	int touchX = static_cast<int>(event.tfinger.x * windowW);
	int touchY = static_cast<int>(event.tfinger.y * windowH);
	window.translateWindowToScriptCoords(touchX, touchY);
	event_x = touchX;
	event_y = touchY;
#else
	event_x = static_cast<int>(event.tfinger.x * window.script_width);
	event_y = static_cast<int>(event.tfinger.y * window.script_height);
#endif

	if (automode_flag)
		return checkClearAutomode(state, type_up);

	if (checkClearTrap(btn_left, btn_right))
		return true;

	state.buttonState.reset();
	state.buttonState.x         = event_x;
	state.buttonState.y         = event_y;
	state.buttonState.down_flag = false;

	if (checkClearSkip(state))
		return true;

	if (!mouseButtonDecision(state, btn_left, btn_right, btn_middle, type_up, type_down))
		return false;

	return checkClearVoice();
}

bool ONScripter::mouseScrollEvent(SDL_MouseWheelEvent &event, EventProcessingState &state) {
	// Under SDL3 a wheel event carries a float, and a touchpad or a two-finger
	// drag sends fractions of a tick many times a second. Keep that precision
	// for the distance scrolled: rounding each one to a whole tick first is what
	// makes touch scrolling move in visible jumps.
	const float scrollTicks = static_cast<float>(event.y);

	// The script-visible value stays whole ticks, unchanged: a drag that has not
	// yet added up to one tick has not scrolled one.
	last_wheelscroll = static_cast<int>(scrollTicks);

	// Resolved here rather than inside the lambda. The lambda runs later, and it
	// used to read last_wheelscroll at that point -- so when several wheel events
	// arrived in one batch, every queued scroll used the last one's value.
	const int scrollDistance = static_cast<int>(mouse_scroll_mul * scrollTicks);

	addToPostponedEventChanges("scroll scrollables", [this, scrollDistance]() {
		auto scrollSprites = [&](AnimationInfo *sprites) {
			for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
				AnimationInfo *scrollElem = &sprites[i];
				if (!scrollElem->exists)
					continue;
				if (scrollElem->scrollable.h > 0 && scrollElem->scrollableInfo.respondsToMouseOver) {
					dynamicProperties.addSpriteProperty(scrollElem, scrollElem->id, scrollElem->type == SPRITE_LSP2, false,
					                                    SPRITE_PROPERTY_SCROLLABLE_Y, scrollDistance, 100, 1, true);
					scrollElem->scrollableInfo.snapType = AnimationInfo::ScrollSnap::NONE;
				}
			}
		};
		scrollSprites(sprite_info);
		scrollSprites(sprite2_info);
	});

	if (scrollTicks > 0 &&
	    ((event_mode & WAIT_TEXT_MODE) ||
	     (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
		state.buttonState.set(-2);
	} else if (scrollTicks < 0 &&
	           ((enable_wheeldown_advance_flag && (event_mode & WAIT_TEXT_MODE)) ||
	            (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
		state.buttonState.set((event_mode & WAIT_TEXT_MODE) ? 0 : -3);
	} else
		return false;

	return checkClearVoice();
}

void ONScripter::shiftHoveredButtonInDirection(int diff) {
	// If we are in this function, our buttons are valid, and a valid default is set.
	int totalButtonCount           = getTotalButtonCount();
	ONScripter::ButtonLink *button = root_button_link.next;

	// If the last known hovered button number is nowhere to be found, then we need to set the link index to the default (0 unless declared with btnhover_d).
	if (buttonNumberToLinkIndex(lastKnownHoveredButtonNumber) == -1) {
		lastKnownHoveredButtonLinkIndex = buttonNumberToLinkIndex(hoveredButtonDefaultNumber);
	}

	auto newLinkIndex = lastKnownHoveredButtonLinkIndex;
	newLinkIndex += diff;
	if (newLinkIndex < 0)
		newLinkIndex = totalButtonCount - 1;
	else if (newLinkIndex >= totalButtonCount)
		newLinkIndex = 0;

	for (int i = 0; i < newLinkIndex; ++i) {
		button = button->next;
	}

	if (button) {
		// Trigger the same code that mouseOverCheck triggers on button hover.
		controlMode = ControlMode::Arrow;
		doHoverButton(true, button->no, newLinkIndex, button);
	}
}

int ONScripter::buttonNumberToLinkIndex(int buttonNo) {
	int totalButtons = getTotalButtonCount();
	ButtonLink *button{root_button_link.next};
	for (int i = 0; i < totalButtons; i++) {
		if (!button) {
			return -1;
		}
		if (button->no == buttonNo) {
			return i;
		}
		button = button->next;
	}
	return -1;
}

int ONScripter::getTotalButtonCount() const {
	int totalButtonCount = 0;
	ButtonLink *button   = root_button_link.next;
	while (button) {
		button = button->next;
		++totalButtonCount;
	}
	return totalButtonCount;
}

// returns true if should break out of the event loop
bool ONScripter::keyDownEvent(SDL_KeyboardEvent &event, EventProcessingState &state) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = onsKeyboardScancode(event);

	int last_ctrl_status = state.keyState.ctrl;

	// keyState.ctrl assignment can't be completely deferred due to caller requiring it; must at least pass the updates to caller
	switch (onsKeyboardScancode(event)) {
#ifdef MACOSX
		case SDL_SCANCODE_LGUI:
		case SDL_SCANCODE_RGUI:
			if (!ons_cfg_options.contains("skip-on-cmd"))
				break;
			if (onsKeyboardScancode(event) == SDL_SCANCODE_LGUI || onsKeyboardScancode(event) == SDL_SCANCODE_RGUI) {
				state.keyState.apple |= 1;
				onsKeyboardScancode(event) = SDL_SCANCODE_LCTRL;
			}
#endif
		case SDL_SCANCODE_RCTRL:
		case SDL_SCANCODE_LCTRL:
			if (onsKeyboardScancode(event) == SDL_SCANCODE_LCTRL || onsKeyboardScancode(event) == SDL_SCANCODE_RCTRL)
				if (skipIsAllowed()) {
					state.keyState.ctrl |= (onsKeyboardScancode(event) == SDL_SCANCODE_LCTRL ? 0x02 : 0x01);
					internal_slowdown_counter = 0; //maybe a slightly wrong place to do it
				}
			if (!skipIsAllowed())
				break; //Skip not allowed, exit
			if (last_ctrl_status != state.keyState.ctrl) {
				skip_effect = true; // allow short-circuiting the current effect with ctrl
				if (video_skip_mode == VideoSkip::Normal) {
					request_video_shutdown = true;
				}
			}
			//Ctrl key: do skip in text
			if (event_mode & (WAIT_INPUT_MODE | WAIT_TEXTOUT_MODE | WAIT_TEXTBTN_MODE)) {
				state.buttonState.set(0);

				if (event_mode & WAIT_WAIT_MODE) {
					for (const auto &a : fetchConstantRefreshActions<WaitAction>()) a->terminate();
				}
				if (event_mode & WAIT_DELAY_MODE) {
					for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
				}

				addToPostponedEventChanges("play click voice", [this]() { playClickVoice(); });
				stopCursorAnimation(clickstr_state);
				return true;
			}
			if (event_mode & (WAIT_SLEEP_MODE)) {
				stopCursorAnimation(clickstr_state);
				return true;
			}
			break;
		case SDL_SCANCODE_RALT:
			state.keyState.opt |= 0x01;
			break;
		case SDL_SCANCODE_LALT:
			state.keyState.opt |= 0x02;
			break;
		case SDL_SCANCODE_RSHIFT:
			state.keyState.shift |= 0x01;
			break;
		case SDL_SCANCODE_LSHIFT:
			state.keyState.shift |= 0x02;
			break;
		default:
			break;
	}

	return false;
}

void ONScripter::keyUpEvent(SDL_KeyboardEvent &event, EventProcessingState &state) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = onsKeyboardScancode(event);

	switch (onsKeyboardScancode(event)) {
#ifdef MACOSX
		case SDL_SCANCODE_LGUI:
		case SDL_SCANCODE_RGUI:
			if (!ons_cfg_options.contains("skip-on-cmd"))
				break;
			state.keyState.apple &= ~1;
#endif
		case SDL_SCANCODE_RCTRL:
			state.keyState.ctrl &= ~0x01;
			break;
		case SDL_SCANCODE_LCTRL:
			state.keyState.ctrl &= ~0x02;
			break;
		case SDL_SCANCODE_RALT:
			state.keyState.opt &= ~0x01;
			break;
		case SDL_SCANCODE_LALT:
			state.keyState.opt &= ~0x02;
			break;
		case SDL_SCANCODE_RSHIFT:
			state.keyState.shift &= ~0x01;
			break;
		case SDL_SCANCODE_LSHIFT:
			state.keyState.shift &= ~0x02;
			break;
		default:
			break;
	}
}

// returns true if should break out of the event loop
bool ONScripter::keyPressEvent(SDL_KeyboardEvent &event, EventProcessingState &state) {
	//reset the button state
	state.buttonState.reset();
	state.buttonState.down_flag = false;

	if (automode_flag)
		return checkClearAutomode(state, event.type == SDL_KEYUP);

	if (event.type == SDL_KEYUP) {
		//'m' is for mute (toggle)
		if (((onsKeyboardScancode(event) == SDL_SCANCODE_M && state.keyState.opt) ||
		     onsKeyboardScancode(event) == ONS_SCANCODE_MUTE) &&
		    !state.keyState.ctrl) {
			addToPostponedEventChanges("setVolumeMute", [this]() {
				if (!script_mute) {
					volume_on_flag = !volume_on_flag;
					setVolumeMute(!volume_on_flag);
					sendToLog(LogLevel::Info, "turned %s volume mute\n", !volume_on_flag ? "on" : "off");
				} else {
					sendToLog(LogLevel::Info, "disallowed atm");
				}
			});
		}

		if ((onsKeyboardScancode(event) == SDL_SCANCODE_E && state.keyState.opt) ||
		    onsKeyboardScancode(event) == ONS_SCANCODE_SCREEN) {
			needs_screenshot = true;
		}

#if !defined(IOS) && !defined(DROID)
		if (onsKeyboardScancode(event) == SDL_SCANCODE_F && state.keyState.opt && !state.keyState.ctrl) {
			addToPostponedEventChanges("toggle fps overlay", [this]() { toggleFpsOverlay(); });
			state.keyState.pressedFlag = true;
			return false;
		}
#endif
	}

	// 's', Return, Enter, or Space will clear (regular) skip mode
	// Yes, just 's' without the modifiers to make it easier.
	if ((event.type == SDL_KEYUP) &&
	    (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_SPACE ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_S ||
	     onsKeyboardScancode(event) == ONS_SCANCODE_SKIP)) {
		if (checkClearSkip(state))
			return true;
	}

	// i to spew some debug information
	/*if (event.type == SDL_KEYUP && onsKeyboardScancode(event) == SDL_SCANCODE_i) {
		sendToLog(LogLevel::Error, "Last executed command lines:\n");
		for (auto &log : script_h.debugCommandLog)
			sendToLog(LogLevel::Error, "%s\n", log.c_str());
	}*/

	if (checkClearTrap((onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	                    onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	                    onsKeyboardScancode(event) == SDL_SCANCODE_SPACE),
	                   onsKeyboardScancode(event) == SDL_SCANCODE_ESCAPE))
		return true;

	//so many ways to 'left-click' a button
	if ((event_mode & WAIT_BUTTON_MODE) &&
	    (((event.type == SDL_KEYUP || btndown_flag) &&
	      ((!getenter_flag && onsKeyboardScancode(event) == SDL_SCANCODE_RETURN) ||
	       (!getenter_flag && onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER))) ||
	     ((spclclk_flag || !useescspc_flag) &&
	      onsKeyboardScancode(event) == SDL_SCANCODE_SPACE))) {
		if (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
		    onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
		    (spclclk_flag && onsKeyboardScancode(event) == SDL_SCANCODE_SPACE)) {
			state.buttonState.set(hoveringButton ? hoveredButtonNumber : 0);
			if (event.type == SDL_KEYDOWN)
				state.buttonState.down_flag = true;
		} else {
			state.buttonState.set(0);
		}
		skip_effect = true;
		if (video_skip_mode == VideoSkip::Normal) {
			request_video_shutdown = true;
		}

		if (event_mode & WAIT_DELAY_MODE) {
			for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
		}

		addToPostponedEventChanges("play click voice", [this]() { playClickVoice(); });
		stopCursorAnimation(clickstr_state);
		return true;
	}

	if (event.type == SDL_KEYDOWN)
		return false;

	if ((event_mode & (WAIT_INPUT_MODE | WAIT_BUTTON_MODE)) &&
	    (autoclick_time == 0 || (event_mode & WAIT_BUTTON_MODE))) {
		//Esc is for 'right-click' (sometimes)
		if (!useescspc_flag && onsKeyboardScancode(event) == SDL_SCANCODE_ESCAPE) {
			state.buttonState.set(-1);
		} else if (useescspc_flag && onsKeyboardScancode(event) == SDL_SCANCODE_ESCAPE) {
			state.buttonState.set(-10);
		} else if (!spclclk_flag && useescspc_flag && onsKeyboardScancode(event) == SDL_SCANCODE_SPACE) {
			state.buttonState.set(-11);
		}
		//'h' or left-arrow for page-up
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_LEFT) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_H) &&
		         ((event_mode & WAIT_TEXT_MODE) ||
		          (usewheel_flag && !getcursor_flag &&
		           (event_mode & WAIT_BUTTON_MODE)))) {
			state.buttonState.set(-2);
		}
		//'l' or right-arrow for page-down
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_RIGHT) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_L) &&
		         ((enable_wheeldown_advance_flag &&
		           (event_mode & WAIT_TEXT_MODE)) ||
		          (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
			if (event_mode & WAIT_TEXT_MODE) {
				state.buttonState.set(0);
			} else {
				state.buttonState.set(-3);
			}
		}
		//'k', 'p', or up-arrow for shift to mouseover next button
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_UP) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_K ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_P) &&
		         (event_mode & WAIT_BUTTON_MODE)) {
			addToPostponedEventChanges("shiftHoveredButtonInDirection", [this]() {
				shiftHoveredButtonInDirection(1);
			});
			return false;
		}
		//'j', 'n', or down-arrow for shift to mouseover previous button
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_DOWN) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_J ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_N) &&
		         (event_mode & WAIT_BUTTON_MODE)) {
			addToPostponedEventChanges("shiftHoveredButtonInDirection", [this]() {
				shiftHoveredButtonInDirection(-1);
			});
			return false;
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_UP || onsKeyboardScancode(event) == SDL_SCANCODE_DOWN || onsKeyboardScancode(event) == SDL_SCANCODE_LEFT || onsKeyboardScancode(event) == SDL_SCANCODE_RIGHT) &&
		           ((enable_wheeldown_advance_flag && (event_mode & WAIT_TEXT_MODE)) ||
		            (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
			addToPostponedEventChanges("change scrollable hovered element", [this, event]() {
				Direction d = getDirection(onsKeyboardScancode(event));
				auto shiftSprites = [&](AnimationInfo *sprites) {
					for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
						AnimationInfo *sptr = &sprites[i];
						if (sptr->visible && sptr->exists && sptr->scrollableInfo.isSpecialScrollable)
							changeScrollableHoveredElement(sptr, d);
					}
				};
				shiftSprites(sprite_info);
				shiftSprites(sprite2_info);
			});
		} else if (getpageup_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_PAGEUP)) {
			state.buttonState.set(-12);
		} else if (getpagedown_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_PAGEDOWN)) {
			state.buttonState.set(-13);
		} else if ((getenter_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN)) ||
		           (getenter_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER))) {
			state.buttonState.set(-19);
		} else if (gettab_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_TAB)) {
			state.buttonState.set(-20);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_UP)) {
			state.buttonState.set(-40);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_RIGHT)) {
			state.buttonState.set(-41);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_DOWN)) {
			state.buttonState.set(-42);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_LEFT)) {
			state.buttonState.set(-43);
		} else if (getinsert_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_INSERT)) {
			state.buttonState.set(-50);
		} else if (getzxc_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_Z)) {
			state.buttonState.set(-51);
		} else if (getzxc_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_X)) {
			state.buttonState.set(-52);
		} else if (getzxc_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_C)) {
			state.buttonState.set(-53);
		} else if (getfunction_flag) {
			if (onsKeyboardScancode(event) == SDL_SCANCODE_F1)
				state.buttonState.set(-21);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F2)
				state.buttonState.set(-22);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F3)
				state.buttonState.set(-23);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F4)
				state.buttonState.set(-24);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F5)
				state.buttonState.set(-25);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F6)
				state.buttonState.set(-26);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F7)
				state.buttonState.set(-27);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F8)
				state.buttonState.set(-28);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F9)
				state.buttonState.set(-29);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F10)
				state.buttonState.set(-30);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F11)
				state.buttonState.set(-31);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F12)
				state.buttonState.set(-32);
		}
		if (state.buttonState.valid_flag) {
			stopCursorAnimation(clickstr_state);
			return true;
		}
	};

	//catch 'left-button click' that fell through?
	if ((event_mode & WAIT_INPUT_MODE) && !state.keyState.pressedFlag &&
	    (autoclick_time == 0 || (event_mode & WAIT_BUTTON_MODE))) {
		//check for "button click"
		if (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
		    onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
		    onsKeyboardScancode(event) == SDL_SCANCODE_SPACE) {
			state.keyState.pressedFlag = true;
			skip_effect                = true;
			if (video_skip_mode == VideoSkip::Normal) {
				request_video_shutdown = true;
			}
			state.buttonState.set(0);

			if (event_mode & WAIT_DELAY_MODE) {
				for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
			}

			addToPostponedEventChanges("play click voice", [this]() { playClickVoice(); });
			stopCursorAnimation(clickstr_state);

			return true;
		}
	}

	if ((event_mode & (WAIT_INPUT_MODE | WAIT_TEXTBTN_MODE | WAIT_TEXTOUT_MODE)) &&
	    !state.keyState.pressedFlag) {
		//'s' is for skip mode
		if (((onsKeyboardScancode(event) == SDL_SCANCODE_S && state.keyState.opt) || onsKeyboardScancode(event) == ONS_SCANCODE_SKIP) &&
		    !automode_flag && !state.keyState.ctrl && skipIsAllowed()) {
			if (!(state.skipMode & SKIP_NORMAL))
				skip_effect = true; // short-circuit a current effect
			state.skipMode |= SKIP_NORMAL;
			internal_slowdown_counter = 0; //maybe a slightly wrong place to do it
			                               //if (onsKeyboardScancode(event) == SDL_SCANCODE_D) state.skipMode |= SKIP_SUPERSKIP; // rocket engines engaged
			//sendToLog(LogLevel::Info, "toggle skip to true\n");
			state.keyState.pressedFlag = true;
			if (video_skip_mode == VideoSkip::Normal) {
				request_video_shutdown = true;
			}
			state.buttonState.set(0);

			if (event_mode & WAIT_WAIT_MODE) {
				for (const auto &a : fetchConstantRefreshActions<WaitAction>()) a->terminate();
			}
			if (event_mode & WAIT_DELAY_MODE) {
				for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
			}

			stopCursorAnimation(clickstr_state);

			return true;
		}
		//'a' is for automode (gamepad L1 maps to this scancode as well)
		if (onsKeyboardScancode(event) == SDL_SCANCODE_A &&
		    !state.keyState.ctrl && mode_ext_flag && !automode_flag) {
			addToPostponedEventChanges("change to automode", [this]() { eventCallbackRequired = true; automode_flag = true; });
			state.skipMode &= ~SKIP_NORMAL;
			sendToLog(LogLevel::Info, "change to automode\n");
			state.keyState.pressedFlag = true;
			state.buttonState.set(0);
			stopCursorAnimation(clickstr_state);

			return true;
		}
	}

#if !defined(IOS) && !defined(DROID)
	//'f' is for fullscreen toggle
	if (onsKeyboardScancode(event) == SDL_SCANCODE_F && !state.keyState.ctrl && !state.keyState.opt) {
		addToPostponedEventChanges("change window mode", []() {
			window.changeMode(true, false, !window.getFullscreen());
		});
	}
#endif

	//using insani's skippable wait
	if ((event_mode & WAIT_SLEEP_MODE) && (onsKeyboardScancode(event) == SDL_SCANCODE_S || onsKeyboardScancode(event) == ONS_SCANCODE_SKIP) && skipIsAllowed()) {
		state.skipMode |= SKIP_TO_WAIT;
		state.skipMode &= ~SKIP_NORMAL;
		state.keyState.pressedFlag = true;
	}
	if ((state.skipMode & SKIP_TO_WAIT) &&
	    (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_SPACE)) {
		state.skipMode &= ~SKIP_TO_WAIT;
		state.keyState.pressedFlag = true;
	}
	if ((event_mode & WAIT_TEXTOUT_MODE) && skipIsAllowed() &&
	    (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_SPACE)) {
		state.skipMode |= (SKIP_TO_WAIT | SKIP_TO_EOL);
		state.keyState.pressedFlag = true;
	}

	if ((onsKeyboardScancode(event) == SDL_SCANCODE_F1) && (version_str != nullptr)) {
		//F1 is for Help (on Windows), so show the About dialog box
		addToPostponedEventChanges("display message box", [this]() {
			window.showSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "About", version_str);
		});

		state.keyState.pressedFlag = true;
	}

	return false;
}

void ONScripter::translateKeyDownEvent(SDL_Event &event, EventProcessingState &state, bool &ret, bool ctrl_toggle) {
	if (state.skipMode & SKIP_SUPERSKIP)
		return;
	if (event.key.type == SDL_JOYBUTTONDOWN) {
		// Translate before mutating: this event object is dispatched once per
		// handler, and rewriting the type first turns an ignored joystick
		// duplicate into a phantom keyboard event for the remaining handlers.
		SDL_Scancode scancode = joyCtrl.transButton(event.jbutton.button, event.jbutton.which);
		if (scancode == SDL_SCANCODE_UNKNOWN)
			return;
		event.key.type            = SDL_KEYDOWN;
		onsKeyboardScancode(event.key) = scancode;
	}

	ret                  = keyDownEvent(event.key, state);
	bool new_ctrl_toggle = ctrl_toggle ^ (state.keyState.ctrl != 0);
	//allow skipping sleep waits with start of ctrl keydown
	ret |= (event_mode & WAIT_SLEEP_MODE) && new_ctrl_toggle;
	if (btndown_flag)
		ret |= keyPressEvent(event.key, state);
	addToPostponedEventChanges([this, state]() {
		keyState             = state.keyState;
		current_button_state = state.buttonState;
		skip_mode            = state.skipMode;
	});
	if (skip_mode != state.skipMode || keyState.ctrl != state.keyState.ctrl)
		eventCallbackRequired = true;
}

void ONScripter::translateKeyUpEvent(SDL_Event &event, EventProcessingState &state, bool &ret) {
	if (state.skipMode & SKIP_SUPERSKIP)
		return;
	if (event.key.type == SDL_JOYBUTTONUP) {
		// Translate before mutating: this event object is dispatched once per
		// handler, and rewriting the type first turns an ignored joystick
		// duplicate into a phantom keyboard event for the remaining handlers.
		SDL_Scancode scancode = joyCtrl.transButton(event.jbutton.button, event.jbutton.which);
		if (scancode == SDL_SCANCODE_UNKNOWN)
			return;
		event.key.type            = SDL_KEYUP;
		onsKeyboardScancode(event.key) = scancode;
	} else if (event.key.type == SDL_JOYHATMOTION) {
		SDL_Scancode scancode = joyCtrl.transHat(event.jhat.value, event.jhat.which);
		if (scancode == SDL_SCANCODE_UNKNOWN)
			return;
		event.key.type            = SDL_KEYUP;
		onsKeyboardScancode(event.key) = scancode;
	}

	keyUpEvent(event.key, state);
	ret = keyPressEvent(event.key, state);
	addToPostponedEventChanges([this, state]() {
		keyState             = state.keyState;
		current_button_state = state.buttonState;
		skip_mode            = state.skipMode;
	});
	if (skip_mode != state.skipMode || keyState.ctrl != state.keyState.ctrl)
		eventCallbackRequired = true;
}

bool ONScripter::mainThreadDowntimeProcessing(bool essentialProcessingOnly) {

	bool didSomething{false};
	if (essentialProcessingOnly && allow_rendering)
		serviceMemoryBudget();

	// Load chunk call
	// Check loadGPUImageByChunks if you want to use this.
	/*if (imageLoader.isActive && !imageLoader.isLoaded) {
		imageLoader.loadChunk();
		didSomething = true;
	}*/

	if (allow_rendering && !essentialProcessingOnly) {
		if (video_skip_mode == VideoSkip::NotPlaying)
			didSomething |= serviceImageAssets();
		didSomething |= gpu.handleScheduledJobs();
	}

	return didSomething;
}

bool ONScripter::handleRegisteredActions(uint64_t ns, bool terminatedOnly) {
	Lock lock(&ons.registeredCRActions);
	bool removed{false};
	auto action = registeredCRActions.begin();
	while (action != registeredCRActions.end()) {
		std::shared_ptr<ConstantRefreshAction> a = *action;
		if (!terminatedOnly)
			a->advance(ns);
		if (a->terminated || a->expired()) {
			a->onExpired();
			action  = registeredCRActions.erase(action);
			removed = true;
			continue;
		} else if (!terminatedOnly) {
			a->run();
		}
		++action;
	}
	return removed;
}

void ONScripter::advanceGameState(uint64_t ns) {
	current_game_state_advance_nanos = ns;

	serviceDiscordPresence();

	handleRegisteredActions(ns);
	camera.update(ns);

	// update animation clocks
	advanceAIclocks(ns);

	// should we make this a function?
	for (auto &ss : spritesets) {
		if (ss.second.warpAmplitude != 0) {
			ss.second.warpClock.tickNanos(ns);
			fillCanvas(true, true);
			flush(refreshMode());
		}
	}

	if (warpAmplitude != 0) {
		warpClock.tickNanos(ns);
		fillCanvas(true, true);
		flush(refreshMode());
	}

	dlgCtrl.advanceDialogueRendering(ns);

	dynamicProperties.advanceNanos(ns);
	dynamicProperties.apply();
}

void ONScripter::constantRefresh() {
	// A flush outside constant refresh only ORs its modes in, so this is the
	// script asking for a redraw since the last frame (new text or a name, say).
	const bool scriptRequestedRefresh = constant_refresh_mode != REFRESH_NONE_MODE;

	if (proceedAnimation() >= 0) {
		if (!before_dirty_rect_scene.isEmpty() || !before_dirty_rect_hud.isEmpty() || camera.has_moved) {
			flush(refreshMode() |
			          (draw_cursor_flag ? REFRESH_CURSOR_MODE : 0) |
			          REFRESH_BEFORESCENE_MODE,
			      &before_dirty_rect_scene.bounding_box_script,
			      &before_dirty_rect_hud.bounding_box_script,
			      false, true);
		}
	}

	bool effectIsOver = false;
	if (effect_current) {
		if (!effect_set) {
			bool terminateEffect = setEffect();
			if (terminateEffect)
				effect_current = nullptr;
			else {
				effect_set = true;
				if (effectskip_flag) {
					if (!skip_enabled)
						event_mode |= WAIT_INPUT_MODE;
					skip_effect = false;
				}
			}
		}
	}
	if (effect_current) {
		if (effectskip_flag && skip_effect && skip_enabled) {
			effect_counter = effect_duration;
			fillCanvas();
		}
		effectIsOver = !doEffect();
		/*sendToLog(LogLevel::Info, "effect_current: %p, effect_set: %i, effectIsOver: %i, pre_screen_render %i, constant_refresh_mode %i\n", effect_current, effect_set, effectIsOver, pre_screen_render, constant_refresh_mode);*/
	}

	RenderRect *hud_rect, *scene_rect;

	if (effectIsOver) {
		hud_rect = scene_rect = nullptr;
	} else if (!effect_current) {
		hud_rect   = &before_dirty_rect_hud.bounding_box_script;
		scene_rect = &before_dirty_rect_scene.bounding_box_script;
	} else {
		// ... do we actually use these rects in the case of effect_current?
		hud_rect   = &dirty_rect_hud.bounding_box_script;
		scene_rect = &dirty_rect_scene.bounding_box_script;
	}

	if (effect_current) {
		if (!pre_screen_render && !effectIsOver)
			errorAndExit("Neither pre_screen_render nor effectIsOver are set during the effect");
		// It is OK to pass refresh modes in here while effect is ongoing, because pre_screen_render should be set here, therefore, nothing new will be created
		// In fact, even REFRESH_BEFORESCENE_MODE is not needed until last_call
		flush(CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE, scene_rect, hud_rect, effect_rect_cleanup, false);
	} else if (display_mode & DISPLAY_MODE_TEXT) {
		//When we are in DISPLAY_MODE_TEXT (and normal mode) we don't clear our rects.
		//The whole window is redrawn only when something in it may have changed; otherwise only
		//the dirty rects are, which while a page waits is just the arrow's.
		const bool textWindowChanged = wndCtrl.extension != lastTextWindowExtension || textBoxOpacity != lastTextBoxOpacity;
		lastTextWindowExtension      = wndCtrl.extension;
		lastTextBoxOpacity           = textBoxOpacity;
		if (scriptRequestedRefresh || dlgCtrl.hasRenderingWork() || camera.has_moved || camera.isMoving() || textWindowChanged)
			addTextWindowClip(before_dirty_rect_hud);
		//Our CR mode is always resetted due to specific style of CR.
		//alphaBlendText gives proper hud_gpu to us, but we (may) update it with our cursors
		if (constant_refresh_mode != REFRESH_NONE_MODE)
			constant_refresh_mode |= (REFRESH_TEXT_MODE | REFRESH_WINDOW_MODE);
		flush(constant_refresh_mode | CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE, scene_rect, hud_rect, true, false);
	} else {
		flush(constant_refresh_mode | CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE, scene_rect, hud_rect, true, false);
	}

	if (effectIsOver) {
		effect_current = nullptr;
		event_mode &= ~(WAIT_INPUT_MODE);
	}

	constant_refresh_mode     = REFRESH_NONE_MODE;
	constant_refresh_executed = true;
}

ONScripter::EventProcessingState::EventProcessingState(unsigned int _handler) {
	keyState    = ons.keyState;
	buttonState = ons.current_button_state;
	skipMode    = ons.skip_mode;
	eventMode   = ons.event_mode;
	handler     = _handler;
}

// Enter and Space, and the keys that move the highlight or turn a page (the arrows, which the D-pad and
// the stick map to, and their letter aliases), act on the press and once: the press goes on as its
// release, and the real release and auto-repeats are dropped (InputPolicy::confirmKey). A move and the
// confirm after it then act in the order they were pressed, even when the keys overlap.
// The handlers dispatch on the event type, so changing the type is enough.
static InputPolicy::ConfirmKey applyConfirmKeyPolicy(SDL_Event &event, bool btndownFlag) {
	SDL_Scancode scancode{SDL_SCANCODE_UNKNOWN};
	bool down{false};
	bool repeat{false};
	switch (event.type) {
		case SDL_KEYDOWN:
		case SDL_KEYUP:
			scancode = onsKeyboardScancode(event.key);
			down     = event.type == SDL_KEYDOWN;
			repeat   = event.key.repeat;
			break;
#if ONS_USE_SDL3
		case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
		case SDL_EVENT_GAMEPAD_BUTTON_UP:
			scancode = joyCtrl.transGamepadButton(event.gbutton.button, event.gbutton.which);
			down     = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
			break;
#endif
		case SDL_JOYBUTTONDOWN:
		case SDL_JOYBUTTONUP:
			scancode = joyCtrl.transButton(event.jbutton.button, event.jbutton.which);
			down     = event.type == SDL_JOYBUTTONDOWN;
			break;
		default:
			return InputPolicy::ConfirmKey::Pass;
	}
	// keyPressEvent's moves: arrows and h/l (page), k/p (up), j/n (down).
	const bool actsOnPress = scancode == SDL_SCANCODE_RETURN || scancode == SDL_SCANCODE_KP_ENTER || scancode == SDL_SCANCODE_SPACE ||
	                         scancode == SDL_SCANCODE_UP || scancode == SDL_SCANCODE_DOWN || scancode == SDL_SCANCODE_LEFT ||
	                         scancode == SDL_SCANCODE_RIGHT || scancode == SDL_SCANCODE_H || scancode == SDL_SCANCODE_L ||
	                         scancode == SDL_SCANCODE_K || scancode == SDL_SCANCODE_P || scancode == SDL_SCANCODE_J ||
	                         scancode == SDL_SCANCODE_N;
	const auto decision = InputPolicy::confirmKey(actsOnPress, down, repeat, btndownFlag);
	if (decision == InputPolicy::ConfirmKey::ActNow) {
		if (event.type == SDL_KEYDOWN)
			event.type = SDL_KEYUP;
#if ONS_USE_SDL3
		else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
			event.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
#endif
		else if (event.type == SDL_JOYBUTTONDOWN)
			event.type = SDL_JOYBUTTONUP;
	}
	return decision;
}

void ONScripter::runEventLoop() {
	Lock lock(&ons.registeredCRActions);

	SDL_Event eventStorage{};
	SDL_Event *event = &eventStorage;
	bool started_in_automode = automode_flag;

	while (true) {
		*event = localEventQueue.back();
		localEventQueue.pop_back();
		if (event->type == SDL_KEYDOWN || event->type == SDL_KEYUP)
			++framePacingTelemetry.keyEvents;
		// A dropped release or repeat: the batch-end event is still queued, so the loop goes on to the next event.
		if (applyConfirmKeyPolicy(*event, btndown_flag) == InputPolicy::ConfirmKey::Swallow)
			continue;

		endOfEventBatch = false;

		if (exitCode.load(std::memory_order_relaxed) != ExitType::None) {
			ons.requestQuit(exitCode);
			return; //dummy
		}

		bool ret{false};
		bool ctrl_toggle{keyState.ctrl != 0};
		bool chunk_reported_return{false};

		bool mouseMotionHandlingDone{false};
		int defaultEventMode{event_mode};

		for (unsigned int handler = 0; handler <= registeredCRActions.size(); handler++) {
			ret = false;
			if (handler == registeredCRActions.size()) {
				event_mode = defaultEventMode;
				if (isWaitingForUserInput() || isWaitingForUserInterrupt()) {
					if (isInputEvent(event->type)) {
						// There should be more, I think
						assert(!((event_mode & WAIT_BUTTON_MODE) || ((event_mode & WAIT_INPUT_MODE) && !effect_current)));
						continue;
					}
				}
			} else {
				const auto &action = registeredCRActions[handler];
				event_mode         = action->eventMode();
				if (!action->handlesEvent(event->type)) {
					// this event type is not handled by this handler
					continue;
				}
			}

			// Handle event with this event_mode
			{
				EventProcessingState state(handler);

				switch (event->type) {
					case SDL_MOUSEMOTION:
						if (mouseMotionHandlingDone)
							break;
						mouseMotionHandlingDone = ret = mouseMoveEvent(event->motion, state);
						addToPostponedEventChanges([this, state]() {
							current_button_state = state.buttonState;
							if (cursorAutoHide) {
								lastCursorMove = ticksNow;
								cursorState(true);
							}
						});
						break;

#if defined(IOS) || defined(DROID)
					case ONS_MULTIGESTURE_EVENT:
#if !defined(ONS_USE_SDL3)
						// Such a thing called crapdroid sends erratic move events on move attempts
						// with a distance of less than 0.00X smth. Here we try to ignore them to some level,
						// since we use gesture events to protect us from accidental r-click (double-tap) during
						/// the scrolling.
						if (std::fabs(event->mgesture.dDist) < 0.01 && std::fabs(event->mgesture.dTheta) < 0.01)
							break;
#endif
					case SDL_FINGERDOWN:
						if (event->type == SDL_FINGERDOWN && !btndown_flag)
							break;
					case SDL_FINGERUP:
						if (state.skipMode & SKIP_SUPERSKIP)
							break;
						ret = touchEvent(*event, state);
						addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; skip_mode = state.skipMode; });
						break;
#else

					case SDL_MOUSEBUTTONDOWN:
						if (state.skipMode & SKIP_SUPERSKIP)
							break;
						if ((event_mode & WAIT_BUTTON_MODE) && event->button.button == SDL_BUTTON_LEFT) {
							int x = event->button.x;
							int y = event->button.y;
							window.translateWindowToScriptCoords(x, y);
							if (beginScrollableScrollbarDrag(x, y))
								break;
						}
						if (!btndown_flag)
							break;
						/* fall through */
					case SDL_MOUSEBUTTONUP:
						if (state.skipMode & SKIP_SUPERSKIP)
							break;
						ret = mousePressEvent(event->button, state);
						addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; skip_mode = state.skipMode; });
						break;

#endif

					case SDL_MOUSEWHEEL:
						ret = mouseScrollEvent(event->wheel, state);
						addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; });
						break;

					case SDL_JOYDEVICEADDED:
						joyCtrl.handleDeviceAdded(event->jdevice.which);
						ret = true;
						break;

					case SDL_JOYDEVICEREMOVED:
						joyCtrl.handleDeviceRemoved(event->jdevice.which);
						ret = true;
						break;

#if ONS_USE_SDL3
					case SDL_EVENT_GAMEPAD_ADDED:
						joyCtrl.handleDeviceAdded(event->gdevice.which);
						ret = true;
						break;

					case SDL_EVENT_GAMEPAD_REMOVED:
						joyCtrl.handleDeviceRemoved(event->gdevice.which);
						ret = true;
						break;

					case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
						SDL_Event keyEvent{};
						keyEvent.type     = SDL_KEYDOWN;
						keyEvent.key.type = SDL_KEYDOWN;
						onsKeyboardScancode(keyEvent.key) = joyCtrl.transGamepadButton(event->gbutton.button, event->gbutton.which);
						if (onsKeyboardScancode(keyEvent.key) != SDL_SCANCODE_UNKNOWN)
							translateKeyDownEvent(keyEvent, state, ret, ctrl_toggle);
						break;
					}

					case SDL_EVENT_GAMEPAD_BUTTON_UP: {
						SDL_Event keyEvent{};
						keyEvent.type     = SDL_KEYUP;
						keyEvent.key.type = SDL_KEYUP;
						onsKeyboardScancode(keyEvent.key) = joyCtrl.transGamepadButton(event->gbutton.button, event->gbutton.which);
						if (onsKeyboardScancode(keyEvent.key) != SDL_SCANCODE_UNKNOWN)
							translateKeyUpEvent(keyEvent, state, ret);
						break;
					}

					case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
#if !defined(DROID)
						auto ke = joyCtrl.transGamepadAxis(event->gaxis);
						// The stick moves like the arrows it maps to: on its push, once.
						if (onsKeyboardScancode(ke.key) != SDL_SCANCODE_UNKNOWN &&
						    applyConfirmKeyPolicy(ke, btndown_flag) != InputPolicy::ConfirmKey::Swallow) {
							if (ke.type == SDL_KEYDOWN)
								translateKeyDownEvent(ke, state, ret, ctrl_toggle);
							else
								translateKeyUpEvent(ke, state, ret);
						}
#endif
						break;
					}
#endif

					case SDL_JOYBUTTONDOWN:
					case SDL_KEYDOWN:
						translateKeyDownEvent(*event, state, ret, ctrl_toggle);
						break;

					case SDL_JOYHATMOTION:
					case SDL_JOYBUTTONUP:
					case SDL_KEYUP:
						translateKeyUpEvent(*event, state, ret);
						break;

					case SDL_JOYAXISMOTION: {
#if !defined(DROID)
						auto ke = joyCtrl.transAxis(event->jaxis);
						// The stick moves like the arrows it maps to: on its push, once.
						if (onsKeyboardScancode(ke.key) != SDL_SCANCODE_UNKNOWN &&
						    applyConfirmKeyPolicy(ke, btndown_flag) != InputPolicy::ConfirmKey::Swallow) {
							if (ke.type == SDL_KEYDOWN)
								translateKeyDownEvent(ke, state, ret, ctrl_toggle);
							else
								translateKeyUpEvent(ke, state, ret);
						}
#endif
						break;
					}

					case ONS_EVENT_BATCH_END:
						endOfEventBatch = true;
						ret             = true;
						break;

					case ONS_CHUNK_EVENT:
						flushEventSub(*event);
						//sendToLog(LogLevel::Info, "ONS_CHUNK_EVENT %d: %x %d %x\n", event.user.code, wave_sample[0], automode_flag, event_mode);
						if (event->user.code != 0 || !(event_mode & WAIT_VOICE_MODE))
							break;
						event_mode &= ~WAIT_VOICE_MODE;

						chunk_reported_return = true;
						// Falls through -- will return from waitEvent (prematurely) after doing a final UPKEEP

					case ONS_UPKEEP_EVENT:
						if ((event_mode & WAIT_VOICE_MODE) && wave_sample[0] && Mix_Playing(0) && !Mix_Paused(0)) {
							break;
						}

						if (!automode_flag && started_in_automode && clickstr_state != CLICK_NONE) {
							started_in_automode = false;
							break;
						}

						if ((event_mode & (WAIT_INPUT_MODE | WAIT_BUTTON_MODE)) &&
						    (clickstr_state == CLICK_WAIT || clickstr_state == CLICK_NEWPAGE)) {
							playClickVoice();
							stopCursorAnimation(clickstr_state);
						}
						ret = chunk_reported_return;
						break; //will return right after this event in ONS_EVENT_BATCH_END, possibly breaks a call from fade event

#if defined(IOS) || defined(DROID)
					case SDL_APP_WILLENTERBACKGROUND:
						// This gets called when the user hits the home button, or gets a call.
						window.setActiveState(false);
						allow_rendering = false;
						sendToLog(LogLevel::Info, "Entering background\n");
						break;
					case SDL_APP_DIDENTERBACKGROUND:
						sendToLog(LogLevel::Info, "Entered background\n");
						break;
					case SDL_APP_WILLENTERFOREGROUND:
						sendToLog(LogLevel::Info, "Leaving background\n");
						break;
					case SDL_APP_DIDENTERFOREGROUND:
						// Your app is interactive and getting CPU again.
						window.setActiveState(true);
						allow_rendering = true;
						markRetainedRainSceneStaticDirty();
						before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
						fullCompositeRequired = true;
						sendToLog(LogLevel::Info, "Left background\n");
						break;
					case SDL_APP_LOWMEMORY:
						sendToLog(LogLevel::Info, "Received low memory warning\n");
						break;
#endif

					case SDL_USEREVENT:
						if (event->user.code == ONS_MUSIC_EVENT ||
						    event->user.code == ONS_SEQMUSIC_EVENT)
							flushEventSub(*event);
						break;

#if defined(ONS_USE_SDL3)
					case SDL_WINDOWEVENT_RESTORED:
					case SDL_WINDOWEVENT_MAXIMIZED:
					case SDL_WINDOWEVENT_RESIZED:
					case SDL_WINDOWEVENT_EXPOSED:
					case SDL_WINDOWEVENT_MOVED:
#else
					case SDL_WINDOWEVENT:
#endif
						fullCompositeRequired = true;
#if defined(DROID)
						// Android changes the surface under a live activity, so
						// this is the only notice the engine gets that its
						// fullscreen geometry is now for the wrong orientation.
						if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_RESIZED) {
							window.applySurfaceGeometry();
							markRetainedRainSceneStaticDirty();
							before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
							// Nothing in the scene changed, so without asking
							// for one the engine would not flip and the stale
							// frame would stay on screen.
							droidResumeRedraw.store(true, std::memory_order_release);
						}
#endif
#ifdef MACOSX
						// OS X specific: We are done exiting fullscreen mode and the animation has finished
						if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_RESTORED && window.getFullscreenFix() && !window.getFullscreen()) {
							if (window.changeMode(false, true))
								fillCanvas(true, true);
						}
						// OS X specific: We are done entering fullscreen mode and the animation has finished
						// Note: this may fail to do its work, if the latter block is not present, but we are guranteed to get
						// SDL_WINDOWEVENT_MAXIMIZED as a last event in entering fullscreen, so we need it to disable getFullscreenFix()
						else if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_MAXIMIZED && window.getFullscreenFix() && window.getFullscreen()) {
							if (window.changeMode(false, true))
								fillCanvas(true, true);
							// OS X specific: We are entering/leaving fullscreen mode and window resizing is in progress
						} else if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_RESIZED) { // Fired by SDL when backing scale factor changes
							addToPostponedEventChanges("backing scale factor changed", []() {
								if (window.changeMode(false, true, window.getFullscreen()))
									ons.fillCanvas(true, true);
							});
						}
#else
						// At least Windows and Linux want us to act on SDL_WINDOWEVENT_EXPOSED
						if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_EXPOSED && window.getFullscreenFix()) {
							if (window.changeMode(false, true))
								fillCanvas(true, true);
						}
#endif
						// At least Linux specific: We are showing some window part that was hidden before
						else if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_EXPOSED || onsWindowEventType(event->window) == SDL_WINDOWEVENT_MOVED) {
							// Now that we have commands like textoff2 we are not allowed to recklessly update hud
							markRetainedRainSceneStaticDirty();
							before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
							//fillCanvas(false, true);
						}

						break;
					case SDL_QUIT:
						endCommand();
						break;
					default:
						break;
				}

				// WARNING: These may be in an improper place, particularly buttonWaitAction.
				// If you intend to respond to a click, put it in mousePressEvent, etc.
				if (handler < registeredCRActions.size()) {
					const auto &action = registeredCRActions[handler];
					auto *bma          = dynamic_cast<ButtonMonitorAction *>(action.get());
					if (bma) {
						if (state.buttonState.valid_flag)
							bma->buttonState = state.buttonState;
					}
					auto *bwa = dynamic_cast<ButtonWaitAction *>(action.get());
					if (bwa) {
						if (state.buttonState.valid_flag) {
							// Regardless of wait-for-voice or not, buttons should always terminate a ButtonWaitAction. (Unless it's async.)
							bwa->buttonState = state.buttonState;
							action->terminate();
						} else if (bwa->eventMode() & WAIT_VOICE_MODE && !(bwa->eventMode() & WAIT_TIMER_MODE) && !bwa->timer_set) {
							// This is a wait-for-voice.
							// When the voice ends, we are expected to expire the wait, or otherwise set up a timer that will expire it later.
							// (If we already went through this code once to set up a timer, then we don't need to do this, of course.)
							if (!(wave_sample[0] && Mix_Playing(0) && !Mix_Paused(0))) {
								// The voice has ended.
								// Is there an additional delay that we're supposed to wait for?
								int32_t additionalWaitTime{0};
								if (!ignore_voicedelay) {
									if (bwa->voiced_txtbtnwait && voicedelay_time)
										additionalWaitTime = voicedelay_time;
									if (bwa->final_voiced_txtbtnwait && final_voicedelay_time)
										additionalWaitTime = final_voicedelay_time;
								}
								// If there's no delay, this will expire immediately. (Same as terminate.)
								bwa->clock.setCountdown(additionalWaitTime);
								bwa->timer_set = true;
							}
						}
					}
				}
			}
		}

		// Execute all postponed changes
		for (auto &f : postponedEventChanges) f();
		postponedEventChanges.clear();
		postponedEventChangeLabels.clear();

		// A wait this event ended is released now, not at the next frame, so the script can go on in this frame.
		// The lock above is held by this thread already; SDL mutexes are recursive.
		if (handleRegisteredActions(0, true))
			actionsReleasedByInput = true;

		// Only return based on the final default handler
		if (ret)
			return;
	}
}
