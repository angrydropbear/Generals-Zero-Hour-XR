// GeneralsX @feature Vulkan 05/12/2026 Checks gx_item_stream.h, which carries
// the Vulkan backend's commands from the game's thread to its recording
// thread: every item arrives once, whole and in order; drain() returns only
// when the taker is done with all of it; a full ring, an item that does not
// fit before the ring's end and a taker gone to sleep are all gone through
// many times over.
//
//   g++ -O2 -std=c++17 -Wall -Wextra -Werror -pthread -ICore/Libraries/Source/d3d8gles/src
//       scripts/qa/item-stream-test.cpp -o item-stream-test && ./item-stream-test
// (one command line)
//
// Prints "ok" and returns 0, or says what went wrong and returns 1.

#include "gx_item_stream.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static uint64_t g_seed = 1;
static uint32_t pick(uint32_t below)
{
	g_seed = g_seed * 6364136223846793005ull + 1442695040888963407ull;
	return (uint32_t)(g_seed >> 33) % below;
}

static uint64_t wordOf(uint64_t item, uint32_t index) { return item * 0x9E3779B97F4A7C15ull + index * 0xC2B2AE3D27D4EB4Full; }

struct Taker {
	std::atomic<uint64_t> taken{0}; // items seen, in order
	std::atomic<uint64_t> wrong{0};
	std::atomic<bool> slow{false};
	void operator()(uint32_t op, const uint64_t *words)
	{
		const uint64_t item = taken.load(std::memory_order_relaxed);
		// An item says how long it is in its op, and which one it is in its first word.
		const uint32_t count = op - 1;
		bool good = count >= 1 && words[0] == item;
		for (uint32_t i = 1; good && i < count; i++) good = words[i] == wordOf(item, i);
		if (!good) wrong.fetch_add(1, std::memory_order_relaxed);
		if (slow.load(std::memory_order_relaxed) && (item & 1023) == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
		taken.store(item + 1, std::memory_order_release);
	}
};

static bool round(uint32_t ringWords, unsigned spinMicros, uint64_t items, uint32_t mostWords, bool slowTaker, const char *name)
{
	GXItemStream stream(ringWords, spinMicros);
	Taker taker;
	taker.slow = slowTaker;
	std::thread thread([&] { stream.run(taker); });

	uint64_t put = 0, drainsChecked = 0;
	bool ok = true;
	while (put < items && ok) {
		const uint32_t burst = 1 + pick(64);
		for (uint32_t b = 0; b < burst && put < items; b++) {
			const uint32_t count = 1 + pick(mostWords);
			uint64_t *words = stream.put(count + 1, count);
			words[0] = put;
			for (uint32_t i = 1; i < count; i++) words[i] = wordOf(put, i);
			put++;
			if (pick(4) == 0) stream.commit();
		}
		const uint32_t then = pick(1000);
		if (then < 200) {
			stream.drain();
			// Everything put must be finished, not merely taken up.
			if (taker.taken.load(std::memory_order_acquire) != put) {
				printf("%s: after drain() the taker had finished %llu of %llu items\n", name,
				       (unsigned long long)taker.taken.load(), (unsigned long long)put);
				ok = false;
			}
			drainsChecked++;
		} else if (then < 600) {
			stream.commit();
		}
		// Now and then long enough for the taker to fall asleep.
		if (then == 999) std::this_thread::sleep_for(std::chrono::microseconds(spinMicros + 2000));
	}
	stream.drain();
	stream.stop();
	thread.join();
	if (taker.taken.load() != put) {
		printf("%s: %llu items put, %llu taken\n", name, (unsigned long long)put, (unsigned long long)taker.taken.load());
		ok = false;
	}
	if (taker.wrong.load() != 0) {
		printf("%s: %llu items arrived out of order or damaged\n", name, (unsigned long long)taker.wrong.load());
		ok = false;
	}
	printf("%s: %llu items, %llu drains checked (%llu had to wait), ring full %llu times, taker woken %llu times: %s\n", name,
	       (unsigned long long)put, (unsigned long long)drainsChecked, (unsigned long long)stream.drains(),
	       (unsigned long long)stream.fullWaits(), (unsigned long long)stream.wakes(), ok ? "ok" : "FAILED");
	return ok;
}

int main()
{
	bool ok = true;
	// A ring far too small: full and wrapped all the time.
	ok = round(64, 50, 2000000, 12, false, "tiny ring") && ok;
	// A taker that never looks twice: asleep whenever it has nothing.
	ok = round(1024, 0, 1000000, 40, false, "no spin") && ok;
	// A taker slower than the putting thread.
	ok = round(256, 20, 300000, 30, true, "slow taker") && ok;
	// As the backend has it.
	ok = round(1u << 16, 200, 4000000, 24, false, "as used") && ok;
	printf("%s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}
