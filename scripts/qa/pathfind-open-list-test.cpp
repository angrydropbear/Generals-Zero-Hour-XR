// Host test for Core/GameEngine/Include/GameLogic/PathfindOpenListFast.h:
// the path finder's open list filled the fast way has to be, after every
// step, the list the retail walk builds. Two sets of cells get the same
// steps, one through the retail code alone, one through the fast way with
// the retail code behind it, the way AIPathfind.cpp uses it; after each step
// every pointer and flag has to agree.
//
//   g++ -O1 -std=c++17 -Wall -Wextra -Werror -ICore/GameEngine/Include/GameLogic
//       scripts/qa/pathfind-open-list-test.cpp -o pathfind-open-list-test

#include "PathfindOpenListFast.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <vector>

struct Info
{
	Info* m_nextOpen = nullptr;
	Info* m_prevOpen = nullptr;
	unsigned short m_totalCost = 0;
	unsigned m_gxListCost = 0;
	bool m_open = false;
	bool m_closed = false;
};

// PathfindCell::forwardInsertionSortRetailCompatible, word for word.
static void retailInsert(Info*& head, Info* self, unsigned cap)
{
	self->m_open = true;
	self->m_closed = false;
	if (head == nullptr) {
		head = self;
		self->m_prevOpen = nullptr;
		self->m_nextOpen = nullptr;
		return;
	}
	Info* current = head;
	Info* previous = nullptr;
	unsigned count = 0;
	while (current && count < cap && current->m_totalCost <= self->m_totalCost) {
		count++;
		previous = current;
		current = current->m_nextOpen;
	}
	if (current) {
		if (current->m_prevOpen)
			current->m_prevOpen->m_nextOpen = self;
		else
			head = self;
		self->m_prevOpen = current->m_prevOpen;
		current->m_prevOpen = self;
		self->m_nextOpen = current;
	} else {
		previous->m_nextOpen = self;
		self->m_prevOpen = previous;
		self->m_nextOpen = nullptr;
	}
}

// PathfindCell::removeFromOpenList, without its tail (nothing retail reads it).
static void retailRemove(Info*& head, Info* self)
{
	if (self->m_nextOpen)
		self->m_nextOpen->m_prevOpen = self->m_prevOpen;
	if (self->m_prevOpen)
		self->m_prevOpen->m_nextOpen = self->m_nextOpen;
	else
		head = self->m_nextOpen;
	self->m_open = false;
	self->m_nextOpen = nullptr;
	self->m_prevOpen = nullptr;
}

// One list with its cells; `useFast` picks the side under test.
struct Side
{
	std::vector<Info> cells;
	Info* head = nullptr;
	GXOpenListFast<Info> books;
	bool useFast = false;
	bool poisoned = false;
	unsigned cap = 5000;
	long fastInserts = 0, walkedInserts = 0, poisonings = 0;

	void poison() { if (!poisoned) ++poisonings; poisoned = true; books.fast = false; }

	// What AIPathfind.cpp does around the three list operations.
	void insert(Info* self)
	{
		if (useFast) {
			if (self->m_closed || self->m_nextOpen || self->m_prevOpen || head == self)
				poison();
			if (!poisoned) {
				if (!head) {
					if (books.fast && books.count != 0) poison();
					else books.restart(nullptr, true);
				}
				if (!poisoned && books.insert(self, head, cap)) {
					self->m_open = true;
					self->m_closed = false;
					++fastInserts;
					return;
				}
			}
			++walkedInserts;
		}
		retailInsert(head, self, cap);
	}
	void remove(Info* self)
	{
		if (useFast && !poisoned) {
			const bool member = (self->m_prevOpen ? self->m_prevOpen->m_nextOpen == self : head == self)
				&& (self->m_nextOpen ? self->m_nextOpen->m_prevOpen == self : true);
			if (!member || !books.removing(self, head))
				poison();
		}
		retailRemove(head, self);
	}
	void reset(Info* newHead)
	{
		if (useFast) {
			if (head) poison();
			books.restart(newHead, !poisoned);
		}
		head = newHead;
	}
	// PathfindCell::releaseOpenList followed by the reset its caller does.
	void release()
	{
		while (head) {
			Info* cur = head;
			head = cur->m_nextOpen;
			cur->m_nextOpen = nullptr;
			cur->m_prevOpen = nullptr;
			cur->m_open = false;
		}
		reset(nullptr);
	}
	// Pathfinder::reset: a new map.
	void newMap()
	{
		for (Info& c : cells) c = Info();
		head = nullptr;
		poisoned = false;
		books.restart(nullptr, true);
	}
};

static long checks = 0;

static bool same(const Side& a, const Side& b)
{
	const auto index = [](const Side& s, const Info* p) { return p ? (long)(p - s.cells.data()) : -1L; };
	if (index(a, a.head) != index(b, b.head)) return false;
	for (size_t i = 0; i < a.cells.size(); ++i) {
		const Info& x = a.cells[i]; const Info& y = b.cells[i];
		if (index(a, x.m_nextOpen) != index(b, y.m_nextOpen) || index(a, x.m_prevOpen) != index(b, y.m_prevOpen)
			|| x.m_totalCost != y.m_totalCost || x.m_open != y.m_open || x.m_closed != y.m_closed)
			return false;
	}
	++checks;
	return true;
}

// The books, when believed, have to be true: the count, the order, and for
// every cost on the list its last cell, with no cost marked that is not there.
static bool booksHold(const Side& s, bool deep)
{
	if (!s.books.fast) return true;
	unsigned n = 0; const Info* previous = nullptr;
	std::map<unsigned, const Info*> lastOf;
	for (const Info* c = s.head; c; c = c->m_nextOpen) {
		if (c->m_prevOpen != previous) return false;
		if (previous && previous->m_gxListCost > c->m_gxListCost) return false;
		lastOf[c->m_gxListCost] = c;
		previous = c;
		if (++n > s.cells.size()) return false;
	}
	if (n != s.books.count) return false;
	for (const auto& kv : lastOf)
		if (!s.books.isMarked(kv.first) || s.books.last[kv.first] != kv.second) return false;
	if (deep) {
		size_t marked = 0;
		for (unsigned w = 0; w < GXOpenListFast<Info>::WORDS; ++w) {
			for (uint64_t word = s.books.bits[w]; word; word &= word - 1) ++marked;
			const bool inTop = (s.books.top[w >> 6] >> (w & 63)) & 1;
			if (inTop != (s.books.bits[w] != 0)) return false;
		}
		if (marked != lastOf.size()) return false;
	}
	return true;
}

struct Run { const char* name; int cells; unsigned cap; int costs; int takes; int mischief; long steps; };

static int run(const Run& r, unsigned seed)
{
	std::mt19937 rng(seed);
	std::unique_ptr<Side> retailSide(new Side), fastSide(new Side);
	Side& retail = *retailSide; Side& fast = *fastSide;
	retail.cells.resize(r.cells); fast.cells.resize(r.cells);
	retail.cap = fast.cap = r.cap;
	fast.useFast = true;
	fast.books.restart(nullptr, true);
	const auto pick = [&](int n) { return (int)(rng() % (unsigned)n); };
	size_t longest = 0;
	for (long step = 0; step < r.steps; ++step) {
		const int what = pick(1000);
		const int i = pick(r.cells);
		const unsigned short cost = (unsigned short)pick(r.costs);
		const int trouble = r.mischief && pick(r.mischief) == 0 ? 1 + pick(5) : 0;
		for (Side* s : { &retail, &fast }) {
			Info* cell = &s->cells[i];
			if (trouble == 1) {
				// taken off the list although it may not be on it
				s->remove(cell);
			} else if (trouble == 2) {
				// a new search begun without the old one cleaned up
				cell->m_nextOpen = cell->m_prevOpen = nullptr; cell->m_open = true; cell->m_closed = false;
				cell->m_totalCost = cost;
				s->reset(cell);
			} else if (trouble == 3) {
				// put on the list although it may be on it already
				cell->m_totalCost = cost;
				s->insert(cell);
			} else if (trouble == 4) {
				// marked as on the closed list, then put on the open one
				if (!cell->m_open) { cell->m_closed = true; cell->m_totalCost = cost; s->insert(cell); }
			} else if (trouble == 5) {
				s->newMap();
			} else if (what < 4) {
				// search over, the next one begun from one cell
				s->release();
				cell->m_nextOpen = cell->m_prevOpen = nullptr; cell->m_open = true; cell->m_closed = false;
				cell->m_totalCost = cost;
				s->reset(cell);
			} else if (what < 6) {
				s->release();
			} else if (what < 6 + 10 * r.takes) {
				// the cheapest cell taken to look at
				if (s->head) s->remove(s->head);
			} else {
				// a neighbour seen: its cost set, taken off if on, put on in order
				cell->m_totalCost = cost;
				if (cell->m_open) s->remove(cell);
				s->insert(cell);
			}
		}
		if (!same(retail, fast)) {
			std::printf("FAIL %s seed %u: the lists differ after step %ld (what %d, trouble %d)\n", r.name, seed, step, what, trouble);
			return 1;
		}
		if (!booksHold(fast, step % 64 == 0)) {
			std::printf("FAIL %s seed %u: the books are wrong after step %ld (what %d, trouble %d)\n", r.name, seed, step, what, trouble);
			return 1;
		}
		if (step % 16 == 0) {
			size_t n = 0;
			for (const Info* c = retail.head; c && n <= retail.cells.size(); c = c->m_nextOpen) ++n;
			if (n > longest) longest = n;
		}
	}
	const long all = fast.fastInserts + fast.walkedInserts;
	std::printf("   %-34s seed %6u: %ld inserts, %5.1f %% the fast way, longest list %zu, %ld poisonings\n", r.name, seed, all,
		all ? 100.0 * fast.fastInserts / all : 0.0, longest, fast.poisonings);
	if (!r.mischief && r.cap > (unsigned)r.cells && fast.walkedInserts != 0) {
		std::printf("FAIL %s seed %u: %ld inserts were walked with nothing wrong\n", r.name, seed, fast.walkedInserts);
		return 1;
	}
	return 0;
}

// A search that grows, as fast as it goes: dearer cells put on, the cheapest
// taken off now and then. Checked at the end, timed both ways.
static int growing(unsigned seed)
{
	const int cells = 4800, rounds = 60;
	double seconds[2] = { 0, 0 };
	std::unique_ptr<Side> sides[2] = { std::unique_ptr<Side>(new Side), std::unique_ptr<Side>(new Side) };
	for (int which = 0; which < 2; ++which) {
		Side& s = *sides[which];
		s.cells.resize(cells);
		s.useFast = which == 1;
		s.books.restart(nullptr, true);
		std::mt19937 rng(seed);
		const auto start = std::chrono::steady_clock::now();
		for (int round = 0; round < rounds; ++round) {
			s.release();
			unsigned short floor = 10;
			for (int next = 0; next < cells; ) {
				if (rng() % 5 == 0 && s.head) {
					floor = s.head->m_totalCost;
					Info* cell = s.head;
					s.remove(cell);
					cell->m_totalCost = (unsigned short)(floor + rng() % 60);
					s.insert(cell);
				} else {
					Info* cell = &s.cells[next++];
					cell->m_totalCost = (unsigned short)(floor + rng() % 60);
					s.insert(cell);
				}
			}
		}
		seconds[which] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	}
	if (!same(*sides[0], *sides[1]) || !booksHold(*sides[1], true)) { std::printf("FAIL growing search seed %u\n", seed); return 1; }
	std::printf("   growing search to %d cells, seed %u: %.3f s the retail way, %.3f s the fast way (%ld walked)\n", cells, seed,
		seconds[0], seconds[1], sides[1]->walkedInserts);
	if (sides[1]->walkedInserts != 0 || seconds[1] > seconds[0]) { std::printf("FAIL growing search: not faster\n"); return 1; }
	return 0;
}

int main()
{
	const Run runs[] = {
		{ "a search, many equal costs",        400, 5000,    12, 52,    0, 300000 },
		{ "a search, spread costs",            400, 5000, 60000, 52,    0, 300000 },
		{ "a search that grows",              1500, 5000,   200, 20,    0, 300000 },
		{ "a long list, short walk limit",     600,   40,    30, 25,    0, 300000 },
		{ "a long list, limit and ties",       600,   17,     4, 25,    0, 300000 },
		{ "things going wrong, often",         120, 5000,    20, 45,   40, 400000 },
		{ "things going wrong, seldom",        300, 5000,   300, 35, 3000, 400000 },
		{ "things going wrong, short limit",   300,   25,    10, 30,  500, 400000 },
	};
	int failed = 0;
	for (const Run& r : runs)
		for (unsigned seed = 1; seed <= 5; ++seed)
			failed += run(r, seed * 7919u);
	for (unsigned seed = 1; seed <= 3; ++seed)
		failed += growing(seed);
	std::printf("%s: %ld states compared\n", failed ? "FAILED" : "ok", checks);
	return failed ? 1 : 0;
}
