// GeneralsX @performance Vulkan 05/12/2026 Which part of the terrain's vertex
// buffers lies on the XR board.
//
// The terrain is drawn as a window of the map, cut into patches of
// `tileLength` x `tileLength` cells, `tilesPerBatch` patches to a vertex
// buffer, and all of it is sent to the GPU whatever the board shows of it: on
// a recorded frame two thirds of the triangles lay off the board, to be cut
// away again by the renderer. `gxTerrainBoardRuns` lists the index ranges that
// can be seen instead: patches wholly off the board are left out, and a patch
// across an edge of the board is drawn from its first to its last row of cells
// that touches the board (rows are the unit: a patch's index buffer holds its
// cells row by row, so a span of rows is one index range).
//
// The window scrolls by moving an origin through the buffers instead of
// rewriting them (HeightMapRenderObjClass::getXWithOrigin), so the cells of a
// patch can be two separate stretches of the map on either axis.
//
// Pure, with no engine types: scripts/qa/xr-terrain-runs-test.cpp.
#pragma once
#include <vector>

struct GXTerrainRun {
	int batch;                                              // which vertex buffer
	unsigned short startIndex, polygons, minVertex, vertices; // DX8Wrapper::Draw_Triangles
};

// Slots `first` to `first + count` of an axis with `cells` cells, whose map
// cell 0 is at slot `origin`: the one or two stretches of map cells they hold,
// as [lo, hi). Returns how many.
inline int gxTerrainSpans(int first, int count, int origin, int cells, int spans[2][2])
{
	int a = first - origin;
	if (a < 0) a += cells;
	if (a >= cells) a -= cells;
	if (a + count <= cells) {
		spans[0][0] = a; spans[0][1] = a + count;
		return 1;
	}
	spans[0][0] = a; spans[0][1] = cells;
	spans[1][0] = 0; spans[1][1] = a + count - cells;
	return 2;
}

// sizeX, sizeY       the window in height samples (one more than its cells)
// originX, originY   the slot that holds the window's first cell
// tilesX, tilesY     patches each way
// rect(x0,y0,x1,y1)  the cells [x0,x1) x [y0,y1) of the window against the
//                    board: 0 wholly off it, 2 wholly on it, 1 anything else
// Returns false, with nothing listed, when the numbers make no sense (the
// caller then draws everything, as without a board).
template <class Rect>
bool gxTerrainBoardRuns(int sizeX, int sizeY, int originX, int originY, int tilesX, int tilesY, int tileLength,
                        int tilesPerBatch, Rect rect, std::vector<GXTerrainRun> &runs)
{
	runs.clear();
	const int cellsX = sizeX - 1, cellsY = sizeY - 1;
	const int tileIndices = tileLength * tileLength * 6, tileVertices = tileLength * tileLength * 4;
	if (cellsX < 1 || cellsY < 1 || tileLength < 1 || tilesPerBatch < 1 || tilesX < 1 || tilesY < 1 ||
	    originX < 0 || originX >= cellsX || originY < 0 || originY >= cellsY ||
	    (tilesX - 1) * tileLength >= cellsX || (tilesY - 1) * tileLength >= cellsY ||
	    tileIndices * tilesPerBatch > 65536 || tileVertices * tilesPerBatch > 65536) return false;
	for (int j = 0; j < tilesY; j++) {
		const int rows = cellsY - j * tileLength < tileLength ? cellsY - j * tileLength : tileLength;
		int ys[2][2];
		const int ny = gxTerrainSpans(j * tileLength, rows, originY, cellsY, ys);
		for (int i = 0; i < tilesX; i++) {
			const int columns = cellsX - i * tileLength < tileLength ? cellsX - i * tileLength : tileLength;
			int xs[2][2];
			const int nx = gxTerrainSpans(i * tileLength, columns, originX, cellsX, xs);
			bool any = false, all = true;
			for (int b = 0; b < ny; b++)
				for (int a = 0; a < nx; a++) {
					const int seen = rect(xs[a][0], ys[b][0], xs[a][1], ys[b][1]);
					any = any || seen != 0;
					all = all && seen == 2;
				}
			if (!any) continue;
			int firstRow = 0, endRow = rows;
			if (!all) {
				// Across an edge: the rows of cells that touch the board.
				firstRow = rows; endRow = 0;
				for (int r = 0; r < rows; r++) {
					int y[2][2];
					gxTerrainSpans(j * tileLength + r, 1, originY, cellsY, y);
					bool rowSeen = false;
					for (int a = 0; a < nx && !rowSeen; a++) rowSeen = rect(xs[a][0], y[0][0], xs[a][1], y[0][1]) != 0;
					if (!rowSeen) continue;
					if (firstRow > r) firstRow = r;
					endRow = r + 1;
				}
				if (endRow <= firstRow) continue;
			}
			const int tile = j * tilesX + i, batch = tile / tilesPerBatch, inBatch = tile % tilesPerBatch;
			const int start = inBatch * tileIndices + firstRow * tileLength * 6;
			const int polygons = (endRow - firstRow) * tileLength * 2;
			const int minVertex = inBatch * tileVertices + firstRow * tileLength * 4;
			const int vertices = (endRow - firstRow) * tileLength * 4;
			if (!runs.empty()) {
				// Straight on from the patch before it: one draw for both.
				GXTerrainRun &last = runs.back();
				if (last.batch == batch && last.startIndex + last.polygons * 3 == start) {
					last.polygons = (unsigned short)(last.polygons + polygons);
					last.vertices = (unsigned short)(minVertex + vertices - last.minVertex);
					continue;
				}
			}
			GXTerrainRun run;
			run.batch = batch;
			run.startIndex = (unsigned short)start;
			run.polygons = (unsigned short)polygons;
			run.minVertex = (unsigned short)minVertex;
			run.vertices = (unsigned short)vertices;
			runs.push_back(run);
		}
	}
	return true;
}
