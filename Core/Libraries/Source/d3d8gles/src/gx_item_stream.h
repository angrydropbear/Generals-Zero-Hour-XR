/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
** gx_item_stream.h - items handed from one thread to one other, in order.
**
** GeneralsX @feature Vulkan 05/12/2026 The Vulkan backend's recording thread
** (vk_pipeline.cpp) takes the commands the game's thread has worked out and
** makes the driver's calls for them. This is what carries them across: a ring
** of 8-byte words that exactly one thread puts items into and exactly one
** other takes them out of, in the order they were put.
**
**  - put() gives room for an item (a number saying what it is, and whole
**    words of whatever it needs). Nothing put is seen by the taker before
**    commit(), so a run of items that belong together goes over in one piece.
**  - drain() returns when the taker has finished everything put so far. After
**    it, and until the next commit(), the taker touches nothing: the putting
**    thread may then do itself what the taker otherwise does.
**  - A full ring makes put() wait for the taker. An item is never split: one
**    that does not fit before the end of the ring starts again at its front.
**  - The taker looks for more for a short while before it goes to sleep, so
**    that a busy stretch costs the putting thread no wake-ups.
**
** Nothing here knows about Vulkan: scripts/qa/item-stream-test.cpp runs it on
** its own.
*/

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

class GXItemStream {
public:
	// words: the ring's size, a power of two. An item may take up to a quarter
	// of it. spinMicros: how long the taker looks for more before it sleeps.
	GXItemStream(uint32_t words, unsigned spinMicros)
		: m_words(new uint64_t[words]), m_size(words), m_mask(words - 1), m_spinMicros(spinMicros)
	{
	}
	~GXItemStream() { delete[] m_words; }
	GXItemStream(const GXItemStream &) = delete;
	GXItemStream &operator=(const GXItemStream &) = delete;

	// ---- The putting thread ------------------------------------------------

	// Room for an item of `words` words, to be filled at once. op is the
	// caller's own, any number but 0.
	uint64_t *put(uint32_t op, uint32_t words)
	{
		const uint32_t total = words + 1; // and its heading
		uint32_t at = (uint32_t)(m_head & m_mask);
		const uint32_t skipped = at + total > m_size ? m_size - at : 0; // the rest of the ring, left empty
		while (m_head + skipped + total - m_takenSeen > m_size) {
			m_takenSeen = m_taken.load(std::memory_order_acquire);
			if (m_head + skipped + total - m_takenSeen <= m_size) break;
			commit(); // or the taker would never get as far as making room
			m_fullWaits++;
			std::this_thread::yield();
		}
		if (skipped) {
			m_words[at] = skipped; // op 0: nothing here, go on at the front
			m_head += skipped;
			at = 0;
		}
		m_words[at] = ((uint64_t)op << 32) | total;
		m_head += total;
		m_put++;
		return &m_words[at + 1];
	}

	// Everything put so far may be taken.
	void commit()
	{
		if (m_head == m_committedSeen) return;
		m_committedSeen = m_head;
		// This store and the load after it, against the taker's store and load
		// in the other order (run): one of the two always sees the other.
		m_committed.store(m_head, std::memory_order_seq_cst);
		if (m_sleeping.load(std::memory_order_seq_cst)) {
			std::lock_guard<std::mutex> lock(m_mutex);
			m_wake.notify_one();
			m_wakes++;
		}
	}

	// Returns when the taker has finished everything put so far.
	void drain()
	{
		commit();
		if (m_taken.load(std::memory_order_acquire) == m_head) return;
		const std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
		for (unsigned turns = 0; m_taken.load(std::memory_order_acquire) != m_head; turns++) {
			if (turns < 4000) relax();
			else std::this_thread::yield();
		}
		m_drainNanos += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count();
		m_drains++;
	}

	// Counted on the putting thread, for it to read: items put, times drain()
	// had to wait and for how long, times put() found the ring full, times the
	// taker had to be woken.
	uint64_t itemsPut() const { return m_put; }
	uint64_t drains() const { return m_drains; }
	uint64_t drainNanos() const { return m_drainNanos; }
	uint64_t fullWaits() const { return m_fullWaits; }
	uint64_t wakes() const { return m_wakes; }
	// Counted by the taker: how long it has spent on items.
	uint64_t busyNanos() const { return m_busyNanos.load(std::memory_order_relaxed); }

	// ---- The taking thread -------------------------------------------------

	// Takes items for good: handle(op, words) for each, in order. Returns
	// after stop(), once nothing is left.
	template<class Handle> void run(Handle &&handle)
	{
		uint64_t tail = m_taken.load(std::memory_order_relaxed);
		for (;;) {
			uint64_t committed = m_committed.load(std::memory_order_acquire);
			if (committed == tail) {
				const std::chrono::steady_clock::time_point until =
					std::chrono::steady_clock::now() + std::chrono::microseconds(m_spinMicros);
				for (unsigned turns = 1; m_spinMicros != 0; turns++) {
					committed = m_committed.load(std::memory_order_acquire);
					if (committed != tail) break;
					relax();
					if ((turns & 31) == 0 && std::chrono::steady_clock::now() >= until) break;
				}
			}
			if (committed == tail) {
				std::unique_lock<std::mutex> lock(m_mutex);
				m_sleeping.store(true, std::memory_order_seq_cst);
				m_wake.wait(lock, [&] {
					return m_committed.load(std::memory_order_seq_cst) != tail || m_stop.load(std::memory_order_seq_cst);
				});
				m_sleeping.store(false, std::memory_order_seq_cst);
				if (m_committed.load(std::memory_order_seq_cst) == tail) return; // stopped, and nothing left
				continue;
			}
			const std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
			while (tail != committed) {
				const uint64_t heading = m_words[tail & m_mask];
				const uint32_t op = (uint32_t)(heading >> 32);
				if (op != 0) handle(op, (const uint64_t *)&m_words[(tail & m_mask) + 1]);
				tail += (uint32_t)heading;
				m_taken.store(tail, std::memory_order_release);
			}
			m_busyNanos.fetch_add(
				(uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count(),
				std::memory_order_relaxed);
		}
	}

	// Any thread: run() returns once it has taken what is committed.
	void stop()
	{
		m_stop.store(true, std::memory_order_seq_cst);
		std::lock_guard<std::mutex> lock(m_mutex);
		m_wake.notify_one();
	}

private:
	static void relax()
	{
#if defined(__aarch64__) || defined(__arm__)
		__asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
		__builtin_ia32_pause();
#endif
	}

	uint64_t *const m_words;
	const uint32_t m_size, m_mask;
	const unsigned m_spinMicros;

	// Places are counted in words since the start and never wrap; the place
	// in the ring is the low bits.
	// The putting thread's own.
	uint64_t m_head = 0;          // where the next item goes
	uint64_t m_committedSeen = 0; // what m_committed holds
	uint64_t m_takenSeen = 0;     // m_taken when last looked at
	uint64_t m_put = 0, m_drains = 0, m_drainNanos = 0, m_fullWaits = 0, m_wakes = 0;

	alignas(64) std::atomic<uint64_t> m_committed{0}; // written by the putting thread
	alignas(64) std::atomic<uint64_t> m_taken{0};     // written by the taker: everything before it is finished
	alignas(64) std::atomic<uint64_t> m_busyNanos{0};
	std::atomic<bool> m_sleeping{false}, m_stop{false};
	std::mutex m_mutex;
	std::condition_variable m_wake;
};
