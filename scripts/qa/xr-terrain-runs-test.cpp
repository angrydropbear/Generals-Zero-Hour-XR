// GeneralsX @test Vulkan 05/12/2026 The terrain patches the XR board shows
// (TerrainBoardRuns.h) against a cell-by-cell count, and the board's test of a
// rectangle of the ground (XrWorld.h).
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -ICore/GameEngineDevice/Include/W3DDevice/GameClient
//       -IGeneralsMD/Code/Main -ICore/Libraries/Source/d3d8gles/include -I<OpenXR headers>
//       scripts/qa/xr-terrain-runs-test.cpp -o test && ./test
//   (-DGX_TERRAIN_RUNS_ONLY leaves XrWorld.h and its OpenXR headers out)
#include "TerrainBoardRuns.h"
#ifndef GX_TERRAIN_RUNS_ONLY
#include "XrWorld.h"
#endif
#include <cstdio>
#include <cstdlib>
#include <random>
static int checks = 0;
#define CHECK(b) do { ++checks; if (!(b)) { fprintf(stderr, "terrain runs check %d failed: %s (line %d)\n", checks, #b, __LINE__); exit(1); } } while (0)

// The engine's own walk from a slot to a map cell (HeightMapRenderObjClass::getXWithOrigin).
static int withOrigin(int slot, int origin, int cells)
{
	slot -= origin;
	if (slot < 0) slot += cells;
	if (slot >= cells) slot -= cells;
	return slot;
}

int main()
{
	const int L = 32, perBatch = 10;
	std::mt19937 random(20261205);
	const auto pick = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(random); };
	long totalCells = 0, totalDrawn = 0, totalSeen = 0;
	for (int round = 0; round < 4000; round++) {
		// A window as XR asks for it (64n + 1), or any size at all (a small map clamps it).
		const int sizeX = round % 3 ? 1 + 64 * pick(2, 8) : pick(2, 400);
		const int sizeY = round % 3 ? 1 + 64 * pick(2, 8) : pick(2, 400);
		const int cellsX = sizeX - 1, cellsY = sizeY - 1;
		const int tilesX = (cellsX + L - 1) / L, tilesY = (cellsY + L - 1) / L;
		const int originX = round % 5 ? pick(0, cellsX - 1) : 0, originY = round % 5 ? pick(0, cellsY - 1) : 0;
		// The board: a rectangle of map cells in halves of a cell, sometimes none of the window.
		const int bx0 = pick(-40, 2 * cellsX), by0 = pick(-40, 2 * cellsY);
		const int bx1 = bx0 + pick(1, 2 * cellsX), by1 = by0 + pick(1, 2 * cellsY);
		const auto rect = [&](int x0, int y0, int x1, int y1) {
			CHECK(x0 >= 0 && y0 >= 0 && x1 > x0 && y1 > y0 && x1 <= cellsX && y1 <= cellsY);
			if (2 * x1 <= bx0 || 2 * x0 >= bx1 || 2 * y1 <= by0 || 2 * y0 >= by1) return 0;
			return 2 * x0 >= bx0 && 2 * x1 <= bx1 && 2 * y0 >= by0 && 2 * y1 <= by1 ? 2 : 1;
		};
		std::vector<GXTerrainRun> runs;
		CHECK(gxTerrainBoardRuns(sizeX, sizeY, originX, originY, tilesX, tilesY, L, perBatch, rect, runs));
		// Which rows of which patch the runs draw.
		std::vector<char> drawn(size_t(tilesX) * tilesY * L, 0);
		int lastBatch = -1, lastEnd = 0;
		for (const GXTerrainRun &run : runs) {
			CHECK(run.polygons > 0 && run.polygons % (L * 2) == 0 && run.startIndex % (L * 6) == 0);
			CHECK(run.minVertex == run.startIndex / 6 * 4 && run.vertices == run.polygons * 2);
			CHECK(run.startIndex + run.polygons * 3 <= L * L * 6 * perBatch);
			// In the order of the buffers, never overlapping, never two where one would do.
			CHECK(run.batch > lastBatch || (run.batch == lastBatch && run.startIndex > lastEnd));
			lastBatch = run.batch;
			lastEnd = run.startIndex + run.polygons * 3;
			for (int row = run.startIndex / (L * 6); row < lastEnd / (L * 6); row++) {
				const size_t at = size_t(run.batch) * perBatch * L + row;
				CHECK(at < drawn.size() && !drawn[at]);
				drawn[at] = 1;
			}
		}
		for (int j = 0; j < tilesY; j++)
			for (int i = 0; i < tilesX; i++) {
				int first = L, last = -1;
				for (int r = 0; r < L; r++) {
					const int slotY = j * L + r;
					bool rowSeen = false;
					for (int c = 0; c < L && slotY < cellsY; c++) {
						const int slotX = i * L + c;
						if (slotX >= cellsX) break;
						const int x = withOrigin(slotX, originX, cellsX), y = withOrigin(slotY, originY, cellsY);
						const bool seen = rect(x, y, x + 1, y + 1) != 0;
						rowSeen = rowSeen || seen;
						totalCells++;
						totalSeen += seen;
					}
					const bool rowDrawn = drawn[size_t(j * tilesX + i) * L + r] != 0;
					CHECK(!rowSeen || rowDrawn); // nothing the board shows is left out
					if (rowSeen) { if (first > r) first = r; last = r; }
					if (rowDrawn) totalDrawn += slotY < cellsY ? (cellsX - i * L < L ? cellsX - i * L : L) : 0;
				}
				// And no more than from the first row seen to the last.
				for (int r = 0; r < L; r++) CHECK((drawn[size_t(j * tilesX + i) * L + r] != 0) == (r >= first && r <= last));
			}
	}
	CHECK(totalDrawn >= totalSeen && totalDrawn < totalCells);
	printf("terrain runs: of %ld cells the board showed %ld and %ld were drawn\n", totalCells, totalSeen, totalDrawn);

	// The whole window on the board: one draw to a buffer, as without a board.
	std::vector<GXTerrainRun> runs;
	CHECK(gxTerrainBoardRuns(321, 321, 77, 5, 10, 10, L, perBatch, [](int, int, int, int) { return 2; }, runs));
	CHECK(runs.size() == 10);
	for (size_t i = 0; i < runs.size(); i++)
		CHECK(runs[i].batch == int(i) && runs[i].startIndex == 0 && runs[i].polygons == 20480 && runs[i].minVertex == 0 &&
		      runs[i].vertices == 40960);
	CHECK(gxTerrainBoardRuns(321, 321, 0, 0, 10, 10, L, perBatch, [](int, int, int, int) { return 0; }, runs) && runs.empty());
	// Numbers that make no sense: the caller draws everything.
	CHECK(!gxTerrainBoardRuns(321, 321, 320, 0, 10, 10, L, perBatch, [](int, int, int, int) { return 2; }, runs));
	CHECK(!gxTerrainBoardRuns(321, 321, 0, 0, 12, 10, L, perBatch, [](int, int, int, int) { return 2; }, runs));
	CHECK(!gxTerrainBoardRuns(321, 321, 0, 0, 10, 10, L, 11, [](int, int, int, int) { return 2; }, runs));
	CHECK(!gxTerrainBoardRuns(1, 321, 0, 0, 1, 10, L, perBatch, [](int, int, int, int) { return 2; }, runs));

#ifndef GX_TERRAIN_RUNS_ONLY
	// A board 1000 world units wide and 500 deep, centred on (1000, 500).
	float board[16];
	CHECK(xrWorldToBoard(board, {1000, 500, 10}, {1, 0, 0}, 1000));
	CHECK(xrBoardRect(board, .5f, 900, 400, 1100, 600, 10) == 2);
	CHECK(xrBoardRect(board, .5f, 501, 251, 1499, 749, 10) == 2);
	CHECK(xrBoardRect(board, .5f, 499, 251, 1499, 749, 10) == 1);
	CHECK(xrBoardRect(board, .5f, 400, 400, 600, 600, 10) == 1);     // across the left edge
	CHECK(xrBoardRect(board, .5f, 0, 0, 2000, 1000, 10) == 1);       // the board lies within it
	CHECK(xrBoardRect(board, .5f, 100, 400, 480, 600, 10) == 0);     // beyond the left edge
	CHECK(xrBoardRect(board, .5f, 100, 400, 495, 600, 10) == 1);     // within the margin of it
	CHECK(xrBoardRect(board, .5f, 1520, 400, 1900, 600, 10) == 0);
	CHECK(xrBoardRect(board, .5f, 900, 770, 1100, 900, 10) == 0);
	CHECK(xrBoardRect(board, .5f, 900, 100, 1100, 230, 10) == 0);
	CHECK(xrBoardRect(board, .5f, 900, 100, 1100, 245, 10) == 1);
	CHECK(xrBoardRect(board, .5f, 1400, 700, 1700, 900, 10) == 1);   // a corner
	// Turned by 45 degrees: a square beyond a corner of the board's own bounding box is off
	// only if all of it is beyond one edge.
	CHECK(xrWorldToBoard(board, {1000, 500, 10}, {.70710678f, .70710678f, 0}, 1000));
	CHECK(xrBoardRect(board, .5f, 980, 480, 1020, 520, 10) == 2);
	CHECK(xrBoardRect(board, .5f, 1400, 900, 1500, 1000, 10) == 0);
	CHECK(xrBoardRect(board, .5f, 1250, 750, 1400, 900, 10) == 1);
	CHECK(xrBoardRect(board, .5f, 700, 900, 800, 1000, 10) == 0);
	const float nan = std::numeric_limits<float>::quiet_NaN();
	CHECK(xrBoardRect(board, .5f, nan, 0, 10, 10, 10) == 1);
#endif
	printf("terrain runs: %d checks passed\n", checks);
	return 0;
}
