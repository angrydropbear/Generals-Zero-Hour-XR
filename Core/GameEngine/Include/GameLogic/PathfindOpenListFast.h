// GeneralsX @feature Vulkan 05/12/2026 The path finder's open list, filled
// faster without changing it.
//
// The retail compatible path finder keeps the cells it still has to look at in
// a list sorted by cost, and puts a cell on it by walking from the head past
// every cell that costs the same or less (PathfindCell::
// forwardInsertionSortRetailCompatible). In a match of eight players on the
// Quest 3 that walk alone is a tenth of the game thread's time.
//
// A cost is sixteen bits, so the place can be looked up instead: for every
// cost the last cell on the list that has it, and a bit map of the costs that
// have one. A new cell goes right behind the last cell of the highest cost not
// above its own, which is where the walk stops, and it is linked between the
// same two neighbours with the same pointers written. The list that comes out
// is the retail list; only the walk is gone.
//
// That holds while the list is in order and these books are right, and both
// are only ever believed, never assumed: whatever does not look as it should
// turns the fast way off without touching anything, and the caller walks as
// before.
//
// Pure, so that scripts/qa/pathfind-open-list-test.cpp can run it against the
// retail walk. Info needs m_nextOpen, m_prevOpen, m_totalCost and
// m_gxListCost (the cost a cell was put on the list with: the path finder sets
// a cell's new cost before it takes the cell off to put it on again).

#pragma once

#include <cstdint>
#include <cstring>

template<class Info>
struct GXOpenListFast
{
	enum { COSTS = 65536, WORDS = COSTS / 64, TOPS = WORDS / 64 };

	Info* last[COSTS];       ///< the last cell of each cost on the list; only where its bit is set
	uint64_t bits[WORDS];    ///< costs with a cell on the list
	uint64_t top[TOPS];      ///< words of `bits` that are not zero
	unsigned count;          ///< cells on the list, while `fast`
	bool fast;               ///< the list is in order and everything above is right
	bool marked;             ///< some bit may be set

	GXOpenListFast() : count(0), fast(false), marked(true) { clear(); }

	static int highest(uint64_t word)
	{
#if defined(__GNUC__) || defined(__clang__)
		return 63 - __builtin_clzll(word);
#else
		int bit = 0;
		while (word >>= 1) ++bit;
		return bit;
#endif
	}

	void clear()
	{
		if (!marked)
			return;
		std::memset(bits, 0, sizeof(bits));
		std::memset(top, 0, sizeof(top));
		marked = false;
	}
	void mark(unsigned cost, Info* cell)
	{
		last[cost] = cell;
		bits[cost >> 6] |= uint64_t(1) << (cost & 63);
		top[cost >> 12] |= uint64_t(1) << ((cost >> 6) & 63);
		marked = true;
	}
	void unmark(unsigned cost)
	{
		bits[cost >> 6] &= ~(uint64_t(1) << (cost & 63));
		if (!bits[cost >> 6])
			top[cost >> 12] &= ~(uint64_t(1) << ((cost >> 6) & 63));
	}
	bool isMarked(unsigned cost) const { return (bits[cost >> 6] >> (cost & 63)) & 1; }

	/// The highest cost on the list that is not above `cost`, or -1.
	int costAtOrBelow(unsigned cost) const
	{
		unsigned word = cost >> 6;
		uint64_t found = bits[word] & (~uint64_t(0) >> (63 - (cost & 63)));
		if (found)
			return int(word << 6) + highest(found);
		int group = int(word >> 6);
		uint64_t lower = top[group] & ((uint64_t(1) << (word & 63)) - 1);
		while (!lower) {
			if (--group < 0)
				return -1;
			lower = top[group];
		}
		word = unsigned(group << 6) + unsigned(highest(lower));
		return int(word << 6) + highest(bits[word]);
	}

	/// The list was set to nothing, or to the one cell `only` that has no
	/// neighbours. `allowed` is the caller's say on whether the fast way may
	/// be used at all.
	void restart(Info* only, bool allowed)
	{
		clear();
		count = 0;
		fast = allowed && (!only || (!only->m_nextOpen && !only->m_prevOpen));
		if (fast && only) {
			only->m_gxListCost = only->m_totalCost;
			mark(only->m_totalCost, only);
			count = 1;
		}
	}

	/// Where the retail walk would put a cell of this cost on the list from
	/// `head`: in front of the returned cell, or behind the last one when it
	/// returns null.
	static Info* retailPlace(Info* head, unsigned cost, unsigned cap)
	{
		Info* current = head;
		unsigned walked = 0;
		while (current && walked < cap && current->m_totalCost <= cost) {
			++walked;
			current = current->m_nextOpen;
		}
		return current;
	}

	/// Puts `self` on the list where the retail walk would. True when done;
	/// false when nothing was touched and the caller has to walk. The retail
	/// walk stops after `cap` cells whatever they cost, so a list that long is
	/// left to it.
	bool insert(Info* self, Info*& head, unsigned cap)
	{
		if (!fast)
			return false;
		const unsigned cost = self->m_totalCost;
		if (!head) {
			if (count != 0) { fast = false; return false; }
			self->m_prevOpen = nullptr;
			self->m_nextOpen = nullptr;
			head = self;
		} else {
			if (count == 0 || count >= cap) { fast = false; return false; }
			const int below = costAtOrBelow(cost);
			if (below < 0) {
				// cheaper than everything: in front of the head, as the walk links it
				if (head->m_prevOpen || head->m_gxListCost <= cost) { fast = false; return false; }
				self->m_prevOpen = nullptr;
				head->m_prevOpen = self;
				self->m_nextOpen = head;
				head = self;
			} else {
				Info* after = last[below];
				Info* before = after->m_nextOpen;
				if (after->m_gxListCost != unsigned(below) || (before && (before->m_gxListCost <= cost || before->m_prevOpen != after))) {
					fast = false;
					return false;
				}
				if (before) {
					// in front of `before`, as the walk links it
					after->m_nextOpen = self;
					self->m_prevOpen = after;
					before->m_prevOpen = self;
					self->m_nextOpen = before;
				} else {
					// behind the last cell
					after->m_nextOpen = self;
					self->m_prevOpen = after;
					self->m_nextOpen = nullptr;
				}
			}
		}
		self->m_gxListCost = cost;
		mark(cost, self);
		++count;
		return true;
	}

	/// To be called before `self` is taken off the list. False when `self`
	/// does not sit on it the way a cell of the list does; the books are not
	/// believed from then on. A cell in the middle of some other chain of
	/// cells looks like a member from here (its neighbours point at it), so
	/// the caller has to see to it that no such chains exist: AIPathfind.cpp
	/// stops using this for the rest of the map at every event that could
	/// leave one behind.
	bool removing(Info* self, Info* head)
	{
		if (!fast)
			return true;
		const unsigned cost = self->m_gxListCost;
		Info* previous = self->m_prevOpen;
		Info* next = self->m_nextOpen;
		const bool member = count > 0 && isMarked(cost)
			&& (previous ? previous->m_nextOpen == self && previous->m_gxListCost <= cost : head == self)
			&& (next ? next->m_prevOpen == self && next->m_gxListCost >= cost : last[cost] == self);
		if (!member) {
			fast = false;
			return false;
		}
		if (last[cost] == self) {
			if (previous && previous->m_gxListCost == cost)
				last[cost] = previous;
			else
				unmark(cost);
		}
		--count;
		return true;
	}
};
