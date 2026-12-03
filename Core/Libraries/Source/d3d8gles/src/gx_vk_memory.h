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
** gx_vk_memory.h - which parts of a block of device memory are in use.
**
** GeneralsX @feature Vulkan 04/12/2026 A driver allows only a few thousand
** separate memory allocations (4096 is a common limit), and a match has more
** textures and buffers than that. So the Vulkan backend asks the driver for
** large blocks and gives each image and buffer a piece of one
** (GXVkPipeline::allocateMemory in vk_pipeline.cpp). This is the bookkeeping
** for one block: plain arithmetic with no Vulkan in it, so the desktop rig
** tests it on its own.
*/

#pragma once

#include <cstdint>
#include <map>

class GXVkFreeSpace {
public:
	GXVkFreeSpace() : m_size(0) {} // no block
	explicit GXVkFreeSpace(uint64_t size) : m_size(size)
	{
		if (size) m_free[0] = size;
	}

	// The lowest free run that can hold `size` bytes starting at a multiple
	// of `alignment` (a power of two). False when there is none.
	bool take(uint64_t size, uint64_t alignment, uint64_t &offset)
	{
		if (!size) return false;
		if (!alignment) alignment = 1;
		for (auto run = m_free.begin(); run != m_free.end(); ++run) {
			const uint64_t start = run->first, end = start + run->second;
			const uint64_t at = (start + alignment - 1) & ~(alignment - 1);
			if (at < start || at > end || end - at < size) continue;
			m_free.erase(run);
			if (at > start) m_free[start] = at - start; // the gap before it stays free
			if (end > at + size) m_free[at + size] = end - (at + size);
			offset = at;
			return true;
		}
		return false;
	}

	// Returns what take() gave out, and joins it to free neighbours.
	void give(uint64_t offset, uint64_t size)
	{
		if (!size || offset >= m_size || size > m_size - offset) return;
		auto next = m_free.lower_bound(offset);
		if (next != m_free.begin()) {
			auto before = next;
			--before;
			if (before->first + before->second >= offset) { // touches (or, wrongly, overlaps) the run before
				const uint64_t end = offset + size;
				offset = before->first;
				size = (end > before->first + before->second ? end : before->first + before->second) - offset;
				m_free.erase(before);
			}
		}
		while (next != m_free.end() && next->first <= offset + size) {
			const uint64_t end = next->first + next->second;
			if (end > offset + size) size = end - offset;
			next = m_free.erase(next);
		}
		m_free[offset] = size;
	}

	// Nothing of it is in use.
	bool empty() const { return m_free.size() == 1 && m_free.begin()->second == m_size; }
	uint64_t size() const { return m_size; }
	uint64_t freeBytes() const
	{
		uint64_t total = 0;
		for (const auto &run : m_free) total += run.second;
		return total;
	}
	size_t runs() const { return m_free.size(); }

private:
	uint64_t m_size;
	std::map<uint64_t, uint64_t> m_free; // offset -> length, never touching each other
};
