#include "ai/coordinator/unifiedproduction_internal.h"

namespace Coordinator
{
    using namespace ProdInternal;

    namespace
    {
        struct DialBucketQueue
        {
            std::int32_t span{0};
            std::int32_t curState{0};
            std::size_t pending{0};
            std::vector<std::vector<std::int32_t>> buckets;

            explicit DialBucketQueue(std::int32_t mp)
                : span(2 * mp + 1), buckets(static_cast<std::size_t>(span))
            {
            }

            void push(std::int32_t state, std::int32_t cell)
            {
                buckets[static_cast<std::size_t>(state % span)].push_back(cell);
                ++pending;
            }

            bool pop(std::int32_t & outState, std::int32_t & outCell)
            {
                while (pending > 0)
                {
                    auto & b = buckets[static_cast<std::size_t>(curState % span)];
                    if (!b.empty())
                    {
                        outState = curState;
                        outCell = b.back();
                        b.pop_back();
                        --pending;
                        return true;
                    }
                    ++curState;
                }
                return false;
            }
        };

        std::vector<std::int32_t> finalizeTurnBins(std::span<const std::int32_t> bestState,
                                                   std::int32_t infState, std::int32_t mp)
        {
            std::vector<std::int32_t> turnsOut(bestState.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
            for (std::size_t i = 0; i < bestState.size(); ++i)
            {
                if (bestState[i] != infState)
                    turnsOut[i] = bestState[i] == 0 ? 0 : (bestState[i] + mp - 1) / mp;
            }
            return turnsOut;
        }

        template <typename PushFn>
        void relaxForwardTurnNeighbors(
            const MobilityCostGrid & grid, int w, int h, std::int32_t mp,
            std::int32_t curState, std::int32_t curIdx, std::vector<std::int32_t> & bestState, PushFn && pushFn)
        {
            if (curState > bestState[static_cast<std::size_t>(curIdx)])
                return;
            const int cx = curIdx % w;
            const int cy = curIdx / w;
            const std::int32_t curTurns = curState == 0 ? 0 : (curState - 1) / mp;
            const std::int32_t curUsed = curState == 0 ? 0 : (curState - curTurns * mp);
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int nx = cx + step.dx;
                const int ny = cy + step.dy;
                if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                    continue;
                const std::size_t nextIdx =
                    static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx);
                const std::int32_t edgeCost = grid.uncheckedCost(nextIdx, dir);
                if (edgeCost == IMPASSABLE_COST || edgeCost > mp)
                    continue;
                const std::int32_t nextState = (curUsed + edgeCost <= mp)
                    ? (curTurns * mp + curUsed + edgeCost)
                    : ((curTurns + 1) * mp + edgeCost);
                if (nextState < bestState[nextIdx])
                {
                    bestState[nextIdx] = nextState;
                    pushFn(nextState, static_cast<std::int32_t>(nextIdx));
                }
            }
        }

        template <typename PushFn>
        void seedReverseTurnTargets(
            const MobilityCostGrid & grid, int w, int h, std::span<const TilePoint> targets,
            std::int32_t minRange, std::int32_t maxRange, std::vector<std::int32_t> & bestState, PushFn && pushFn)
        {
            const auto seedCell = [&](int x, int y) {
                const std::int32_t idx = y * w + x;
                if (bestState[static_cast<std::size_t>(idx)] > 0)
                {
                    bestState[static_cast<std::size_t>(idx)] = 0;
                    pushFn(0, idx);
                }
            };
            for (const TilePoint t : targets)
            {
                if (!grid.onGrid(t.x, t.y))
                    continue;
                if (minRange == 0)
                    seedCell(t.x, t.y);
                if (maxRange < 1)
                    continue;
                const int x0 = std::max(0, t.x - maxRange);
                const int x1 = std::min(w - 1, t.x + maxRange);
                const int y0 = std::max(0, t.y - maxRange);
                const int y1 = std::min(h - 1, t.y + maxRange);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const int d = std::abs(x - t.x) + std::abs(y - t.y);
                        if (d >= minRange && d <= maxRange && grid.tileEnterable(x, y))
                            seedCell(x, y);
                    }
                }
            }
        }

        template <typename PushFn>
        void relaxReverseTurnNeighbors(
            const MobilityCostGrid & grid, int w, int h, std::int32_t mp,
            std::int32_t curState, std::int32_t curIdx, std::vector<std::int32_t> & bestState, PushFn && pushFn)
        {
            if (curState > bestState[static_cast<std::size_t>(curIdx)])
                return;
            const int cx = curIdx % w;
            const int cy = curIdx / w;
            const std::int32_t curTurns = curState == 0 ? 0 : (curState - 1) / mp;
            const std::int32_t curUsed = curState == 0 ? 0 : (curState - curTurns * mp);
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int px = cx - step.dx;
                const int py = cy - step.dy;
                if (px < 0 || py < 0 || px >= w || py >= h)
                    continue;
                const std::int32_t edgeCost = grid.uncheckedCost(static_cast<std::size_t>(curIdx), dir);
                if (edgeCost == IMPASSABLE_COST || edgeCost > mp)
                    continue;
                const std::size_t prevIdx =
                    static_cast<std::size_t>(py) * static_cast<std::size_t>(w) + static_cast<std::size_t>(px);
                const std::int32_t nextState = (curUsed + edgeCost <= mp)
                    ? (curTurns * mp + curUsed + edgeCost)
                    : ((curTurns + 1) * mp + edgeCost);
                if (nextState < bestState[prevIdx])
                {
                    bestState[prevIdx] = nextState;
                    pushFn(nextState, static_cast<std::int32_t>(prevIdx));
                }
            }
        }

        void expandSafeCorridorRing(
            int width, int height, const std::vector<std::uint8_t> & passable,
            const std::vector<std::uint8_t> & from, const std::vector<std::uint8_t> & forbidden,
            std::vector<std::uint8_t> & dst)
        {
            const std::size_t wU = static_cast<std::size_t>(width);
            for (std::size_t u = 0; u < passable.size(); ++u)
            {
                if (from[u] == 0)
                    continue;
                const int ux = static_cast<int>(u % wU);
                const int uy = static_cast<int>(u / wU);
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector st = entryStep(dir);
                    const int vx = ux + st.dx;
                    const int vy = uy + st.dy;
                    if (vx < 0 || vx >= width || vy < 0 || vy >= height)
                        continue;
                    const std::size_t v = static_cast<std::size_t>(vy) * wU + static_cast<std::size_t>(vx);
                    if (passable[v] == 0 || forbidden[v] != 0)
                        continue;
                    bool touchesForbidden = false;
                    for (const EntryDirection dir2 : ENTRY_DIRECTIONS)
                    {
                        const StepVector st2 = entryStep(dir2);
                        const int wx = vx + st2.dx;
                        const int wy = vy + st2.dy;
                        if (wx >= 0 && wx < width && wy >= 0 && wy < height &&
                            forbidden[static_cast<std::size_t>(wy) * wU + static_cast<std::size_t>(wx)] != 0)
                        {
                            touchesForbidden = true;
                            break;
                        }
                    }
                    if (!touchesForbidden)
                        dst[v] = 1;
                }
            }
        }

        std::int32_t runVertexDinicFlow(
            const MobilityCostGrid & grid, int width, int height, std::size_t cells,
            std::span<const std::uint8_t> passable, std::size_t dirCount, std::span<const int> oppDir,
            const std::vector<std::uint8_t> & inSource, const std::vector<std::uint8_t> & inSink,
            std::int32_t & capSrcOut, std::int32_t & capSnkOut, bool & directAdjOut)
        {
            static constexpr std::size_t NODE_STRIDE = 2;
            const auto cellOf = [width](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) +
                       static_cast<std::size_t>(t.x);
            };
            capSrcOut = 0;
            capSnkOut = 0;
            directAdjOut = false;
            std::vector<std::size_t> sourceCells;
            bool anySink = false;
            for (std::size_t u = 0; u < cells; ++u)
            {
                if (inSource[u] != 0)
                    sourceCells.push_back(u);
                else if (inSink[u] != 0)
                    anySink = true;
            }
            if (sourceCells.empty() || !anySink)
                return 0;
            std::vector<std::uint8_t> srcNeighborMark(cells, 0);
            std::vector<std::uint8_t> snkNeighborMark(cells, 0);
            for (std::size_t u = 0; u < cells; ++u)
            {
                if (passable[u] == 0)
                    continue;
                const int ux = static_cast<int>(u % static_cast<std::size_t>(width));
                const int uy = static_cast<int>(u / static_cast<std::size_t>(width));
                if (inSource[u] != 0)
                {
                    for (std::size_t di = 0; di < dirCount; ++di)
                    {
                        const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                        const int vx = ux + st.dx;
                        const int vy = uy + st.dy;
                        if (vx < 0 || vx >= width || vy < 0 || vy >= height)
                            continue;
                        const std::size_t v = cellOf({vx, vy});
                        if (passable[v] == 0 || grid.uncheckedCost(v, ENTRY_DIRECTIONS[di]) == IMPASSABLE_COST)
                            continue;
                        if (inSink[v] != 0)
                        {
                            directAdjOut = true;
                            return 0;
                        }
                        if (inSource[v] == 0 && srcNeighborMark[v] == 0)
                        {
                            srcNeighborMark[v] = 1;
                            ++capSrcOut;
                        }
                    }
                }
                else if (inSink[u] != 0)
                {
                    for (std::size_t di = 0; di < dirCount; ++di)
                    {
                        const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                        const int wx = ux + st.dx;
                        const int wy = uy + st.dy;
                        if (wx < 0 || wx >= width || wy < 0 || wy >= height)
                            continue;
                        const std::size_t w = cellOf({wx, wy});
                        const int dirWToU = oppDir[di];
                        if (passable[w] == 0 || inSource[w] != 0 || inSink[w] != 0)
                            continue;
                        if (grid.uncheckedCost(u, ENTRY_DIRECTIONS[static_cast<std::size_t>(dirWToU)]) == IMPASSABLE_COST)
                            continue;
                        if (snkNeighborMark[w] == 0)
                        {
                            snkNeighborMark[w] = 1;
                            ++capSnkOut;
                        }
                    }
                }
            }
            if (capSrcOut <= 0 || capSnkOut <= 0)
                return 0;
            const std::size_t nodeCount = cells * NODE_STRIDE;
            std::vector<int> vFlow(cells, 0);
            std::vector<int> eFlow(cells * dirCount, 0);
            std::vector<std::int32_t> level(nodeCount, 0);
            std::vector<std::uint32_t> levelGen(nodeCount, 0);
            std::vector<int> curArc(nodeCount, 0);
            std::vector<std::uint32_t> curArcGen(nodeCount, 0);
            std::uint32_t dinicGen = 0;
            std::vector<std::size_t> bfsQueue;
            bfsQueue.reserve(nodeCount);
            struct DinicFrame
            {
                std::size_t state{0};
                int chosenArc{-1};
                std::size_t nextState{0};
            };
            std::vector<DinicFrame> dfsStack;
            dfsStack.reserve(nodeCount);
            std::int32_t flow = 0;
            while (true)
            {
                if (++dinicGen == 0)
                {
                    std::ranges::fill(levelGen, 0);
                    std::ranges::fill(curArcGen, 0);
                    dinicGen = 1;
                }
                bfsQueue.clear();
                for (const std::size_t u : sourceCells)
                {
                    const std::size_t outNode = u * NODE_STRIDE + 1;
                    levelGen[outNode] = dinicGen;
                    level[outNode] = 0;
                    bfsQueue.push_back(outNode);
                }
                std::int32_t sinkLevel = std::numeric_limits<std::int32_t>::max();
                for (std::size_t qi = 0; qi < bfsQueue.size(); ++qi)
                {
                    const std::size_t state = bfsQueue[qi];
                    const std::int32_t curL = level[state];
                    if (curL >= sinkLevel)
                        break;
                    const std::size_t u = state / NODE_STRIDE;
                    const bool isOut = (state % NODE_STRIDE) == 1;
                    const int ux = static_cast<int>(u % static_cast<std::size_t>(width));
                    const int uy = static_cast<int>(u / static_cast<std::size_t>(width));
                    if (!isOut)
                    {
                        if (inSink[u] != 0)
                        {
                            sinkLevel = curL;
                            continue;
                        }
                        if (inSource[u] == 0 && vFlow[u] == 0)
                        {
                            const std::size_t outU = u * NODE_STRIDE + 1;
                            if (levelGen[outU] != dinicGen)
                            {
                                levelGen[outU] = dinicGen;
                                level[outU] = curL + 1;
                                bfsQueue.push_back(outU);
                            }
                        }
                        for (std::size_t di = 0; di < dirCount; ++di)
                        {
                            const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                            const int wx = ux + st.dx;
                            const int wy = uy + st.dy;
                            if (wx < 0 || wx >= width || wy < 0 || wy >= height)
                                continue;
                            const std::size_t w = cellOf({wx, wy});
                            if (passable[w] == 0)
                                continue;
                            const int dirWToU = oppDir[di];
                            if (eFlow[w * dirCount + static_cast<std::size_t>(dirWToU)] == 1)
                            {
                                const std::size_t outW = w * NODE_STRIDE + 1;
                                if (levelGen[outW] != dinicGen)
                                {
                                    levelGen[outW] = dinicGen;
                                    level[outW] = curL + 1;
                                    bfsQueue.push_back(outW);
                                }
                            }
                        }
                    }
                    else
                    {
                        if (inSource[u] == 0 && vFlow[u] == 1)
                        {
                            const std::size_t inU = u * NODE_STRIDE;
                            if (levelGen[inU] != dinicGen)
                            {
                                levelGen[inU] = dinicGen;
                                level[inU] = curL + 1;
                                bfsQueue.push_back(inU);
                            }
                        }
                        for (std::size_t di = 0; di < dirCount; ++di)
                        {
                            const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                            const int vx = ux + st.dx;
                            const int vy = uy + st.dy;
                            if (vx < 0 || vx >= width || vy < 0 || vy >= height)
                                continue;
                            const std::size_t v = cellOf({vx, vy});
                            if (passable[v] == 0 || grid.uncheckedCost(v, ENTRY_DIRECTIONS[di]) == IMPASSABLE_COST)
                                continue;
                            if (eFlow[u * dirCount + di] < 1)
                            {
                                const std::size_t inV = v * NODE_STRIDE;
                                if (levelGen[inV] != dinicGen)
                                {
                                    levelGen[inV] = dinicGen;
                                    level[inV] = curL + 1;
                                    bfsQueue.push_back(inV);
                                    if (inSink[v] != 0 && curL + 1 < sinkLevel)
                                        sinkLevel = curL + 1;
                                }
                            }
                        }
                    }
                }
                if (sinkLevel == std::numeric_limits<std::int32_t>::max())
                    break;
                const int totalArcs = static_cast<int>(dirCount) + 1;
                for (const std::size_t srcU : sourceCells)
                {
                    const std::size_t rootState = srcU * NODE_STRIDE + 1;
                    while (true)
                    {
                        dfsStack.clear();
                        dfsStack.push_back({rootState, -1, 0});
                        bool augmented = false;
                        while (!dfsStack.empty())
                        {
                            auto & frame = dfsStack.back();
                            const std::size_t state = frame.state;
                            const std::size_t u = state / NODE_STRIDE;
                            const bool isOut = (state % NODE_STRIDE) == 1;
                            if (!isOut && inSink[u] != 0)
                            {
                                for (std::size_t fi = 0; fi + 1 < dfsStack.size(); ++fi)
                                {
                                    const auto & pf = dfsStack[fi];
                                    const std::size_t pu = pf.state / NODE_STRIDE;
                                    const bool pOut = (pf.state % NODE_STRIDE) == 1;
                                    const std::size_t nu = pf.nextState / NODE_STRIDE;
                                    if (!pOut)
                                    {
                                        if (pf.chosenArc == 0)
                                        {
                                            vFlow[pu] = 1;
                                        }
                                        else
                                        {
                                            const std::size_t di = static_cast<std::size_t>(pf.chosenArc - 1);
                                            const int dirWToU = oppDir[di];
                                            --eFlow[nu * dirCount + static_cast<std::size_t>(dirWToU)];
                                            ++eFlow[pu * dirCount + di];
                                        }
                                    }
                                    else
                                    {
                                        if (pf.chosenArc == 0)
                                        {
                                            vFlow[pu] = 0;
                                        }
                                        else
                                        {
                                            const std::size_t di = static_cast<std::size_t>(pf.chosenArc - 1);
                                            ++eFlow[pu * dirCount + di];
                                            --eFlow[nu * dirCount + static_cast<std::size_t>(oppDir[di])];
                                        }
                                    }
                                }
                                ++flow;
                                augmented = true;
                                break;
                            }
                            if (curArcGen[state] != dinicGen)
                            {
                                curArcGen[state] = dinicGen;
                                curArc[state] = 0;
                            }
                            const std::int32_t nextL = level[state] + 1;
                            const int ux = static_cast<int>(u % static_cast<std::size_t>(width));
                            const int uy = static_cast<int>(u / static_cast<std::size_t>(width));
                            bool advanced = false;
                            if (nextL <= sinkLevel)
                            {
                                int & arc = curArc[state];
                                while (arc < totalArcs)
                                {
                                    if (!isOut)
                                    {
                                        if (arc == 0)
                                        {
                                            if (inSource[u] == 0 && vFlow[u] == 0)
                                            {
                                                const std::size_t outU = u * NODE_STRIDE + 1;
                                                if (levelGen[outU] == dinicGen && level[outU] == nextL)
                                                {
                                                    frame.chosenArc = 0;
                                                    frame.nextState = outU;
                                                    dfsStack.push_back({outU, -1, 0});
                                                    advanced = true;
                                                    break;
                                                }
                                            }
                                        }
                                        else
                                        {
                                            const std::size_t di = static_cast<std::size_t>(arc - 1);
                                            const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                                            const int wx = ux + st.dx;
                                            const int wy = uy + st.dy;
                                            if (wx >= 0 && wx < width && wy >= 0 && wy < height)
                                            {
                                                const std::size_t w = cellOf({wx, wy});
                                                if (passable[w] != 0)
                                                {
                                                    const int dirWToU = oppDir[di];
                                                    if (eFlow[w * dirCount + static_cast<std::size_t>(dirWToU)] == 1)
                                                    {
                                                        const std::size_t outW = w * NODE_STRIDE + 1;
                                                        if (levelGen[outW] == dinicGen && level[outW] == nextL)
                                                        {
                                                            frame.chosenArc = arc;
                                                            frame.nextState = outW;
                                                            dfsStack.push_back({outW, -1, 0});
                                                            advanced = true;
                                                            break;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    else
                                    {
                                        if (arc == 0)
                                        {
                                            if (inSource[u] == 0 && vFlow[u] == 1)
                                            {
                                                const std::size_t inU = u * NODE_STRIDE;
                                                if (levelGen[inU] == dinicGen && level[inU] == nextL)
                                                {
                                                    frame.chosenArc = 0;
                                                    frame.nextState = inU;
                                                    dfsStack.push_back({inU, -1, 0});
                                                    advanced = true;
                                                    break;
                                                }
                                            }
                                        }
                                        else
                                        {
                                            const std::size_t di = static_cast<std::size_t>(arc - 1);
                                            const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                                            const int vx = ux + st.dx;
                                            const int vy = uy + st.dy;
                                            if (vx >= 0 && vx < width && vy >= 0 && vy < height)
                                            {
                                                const std::size_t v = cellOf({vx, vy});
                                                if (passable[v] != 0 &&
                                                    grid.uncheckedCost(v, ENTRY_DIRECTIONS[di]) != IMPASSABLE_COST &&
                                                    eFlow[u * dirCount + di] < 1)
                                                {
                                                    const std::size_t inV = v * NODE_STRIDE;
                                                    if (levelGen[inV] == dinicGen && level[inV] == nextL)
                                                    {
                                                        frame.chosenArc = arc;
                                                        frame.nextState = inV;
                                                        dfsStack.push_back({inV, -1, 0});
                                                        advanced = true;
                                                        break;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    ++arc;
                                }
                            }
                            if (!advanced)
                            {
                                curArc[state] = totalArcs;
                                dfsStack.pop_back();
                                if (!dfsStack.empty())
                                    ++curArc[dfsStack.back().state];
                            }
                        }
                        if (!augmented)
                            break;
                    }
                }
            }
            return flow;
        }
    } // namespace

    bool UnifiedProductionModel::tileEnterable(const MobilityCostGrid & grid, TilePoint t)
    {
        return grid.tileEnterable(t.x, t.y);
    }

    // Exact turn-stepped Dijkstra matching pathfindingsystem.cpp:183 (unused MP cannot carry across turn boundaries).
    std::vector<std::int32_t> buildTurnSteppedTurns(const MobilityCostGrid & grid, TilePoint origin, std::int32_t mp)
    {
        const int w = grid.width();
        const int h = grid.height();
        const std::size_t n = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
        std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
        if (n == 0 || mp <= 0 || !grid.onGrid(origin.x, origin.y))
            return turnsOut;
        if (grid.maxEdgeCost() <= 1)
        {
            const std::vector<std::int32_t> dist = computeForwardDistances(grid, origin);
            for (std::size_t i = 0; i < n && i < dist.size(); ++i)
            {
                if (dist[i] < std::numeric_limits<std::int32_t>::max())
                    turnsOut[i] = dist[i] == 0 ? 0 : (dist[i] + mp - 1) / mp;
            }
            return turnsOut;
        }
        constexpr std::int32_t INF_STATE = std::numeric_limits<std::int32_t>::max();
        std::vector<std::int32_t> bestState(n, INF_STATE);
        const std::int32_t startIdx = origin.y * w + origin.x;
        bestState[static_cast<std::size_t>(startIdx)] = 0;

        if (mp <= MAX_DIAL_MP)
        {
            DialBucketQueue dial(mp);
            dial.push(0, startIdx);
            std::int32_t curState = 0;
            std::int32_t curIdx = 0;
            auto pushDial = [&](std::int32_t st, std::int32_t idx) { dial.push(st, idx); };
            while (dial.pop(curState, curIdx))
                relaxForwardTurnNeighbors(grid, w, h, mp, curState, curIdx, bestState, pushDial);
        }
        else
        {
            using QNode = std::pair<std::int32_t, std::int32_t>;
            constexpr auto qCmp = [](const QNode & a, const QNode & b) { return a.first > b.first; };
            std::vector<QNode> heap;
            heap.reserve(n / 2 + 1);
            heap.emplace_back(0, startIdx);
            auto pushHeap = [&](std::int32_t st, std::int32_t idx) {
                heap.emplace_back(st, idx);
                std::push_heap(heap.begin(), heap.end(), qCmp);
            };
            while (!heap.empty())
            {
                std::pop_heap(heap.begin(), heap.end(), qCmp);
                const auto [curState, curIdx] = heap.back();
                heap.pop_back();
                relaxForwardTurnNeighbors(grid, w, h, mp, curState, curIdx, bestState, pushHeap);
            }
        }
        return finalizeTurnBins(bestState, INF_STATE, mp);
    }

    // Reversing a path's edge sequence preserves the minimum number of <= mp turn bins identically.
    std::vector<std::int32_t> buildReverseTurnSteppedTurns(const MobilityCostGrid & grid,
                                                           std::span<const TilePoint> targets,
                                                           std::int32_t minRange, std::int32_t maxRange,
                                                           std::int32_t mp)
    {
        const int w = grid.width();
        const int h = grid.height();
        const std::size_t n = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
        std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
        if (n == 0 || mp <= 0 || targets.empty())
            return turnsOut;
        if (grid.maxEdgeCost() <= 1)
        {
            const std::vector<std::int32_t> dist = computeReverseDistances(grid, targets, minRange, maxRange);
            for (std::size_t i = 0; i < n && i < dist.size(); ++i)
            {
                if (dist[i] < std::numeric_limits<std::int32_t>::max())
                    turnsOut[i] = dist[i] == 0 ? 0 : (dist[i] + mp - 1) / mp;
            }
            return turnsOut;
        }
        constexpr std::int32_t INF_STATE = std::numeric_limits<std::int32_t>::max();
        std::vector<std::int32_t> bestState(n, INF_STATE);

        if (mp <= MAX_DIAL_MP)
        {
            DialBucketQueue dial(mp);
            auto pushDial = [&](std::int32_t st, std::int32_t idx) { dial.push(st, idx); };
            seedReverseTurnTargets(grid, w, h, targets, minRange, maxRange, bestState, pushDial);
            std::int32_t curState = 0;
            std::int32_t curIdx = 0;
            while (dial.pop(curState, curIdx))
                relaxReverseTurnNeighbors(grid, w, h, mp, curState, curIdx, bestState, pushDial);
        }
        else
        {
            using QNode = std::pair<std::int32_t, std::int32_t>;
            constexpr auto qCmp = [](const QNode & a, const QNode & b) { return a.first > b.first; };
            std::vector<QNode> heap;
            heap.reserve(n / 2 + 1);
            auto pushHeap = [&](std::int32_t st, std::int32_t idx) {
                heap.emplace_back(st, idx);
                std::push_heap(heap.begin(), heap.end(), qCmp);
            };
            seedReverseTurnTargets(grid, w, h, targets, minRange, maxRange, bestState, pushHeap);
            while (!heap.empty())
            {
                std::pop_heap(heap.begin(), heap.end(), qCmp);
                const auto [curState, curIdx] = heap.back();
                heap.pop_back();
                relaxReverseTurnNeighbors(grid, w, h, mp, curState, curIdx, bestState, pushHeap);
            }
        }
        return finalizeTurnBins(bestState, INF_STATE, mp);
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildReverseDistances(int gridId, std::span<const TilePoint> targets,
                                                std::int32_t minRange, std::int32_t maxRange) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || targets.empty())
        {
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            return std::vector<std::int32_t>(cells, std::numeric_limits<std::int32_t>::max());
        }
        return computeReverseDistances(m_input.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange);
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildReverseTurnSteppedTurns(
        int gridId, std::span<const TilePoint> targets, std::int32_t minRange, std::int32_t maxRange,
        std::int32_t movementPoints) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || targets.empty() || movementPoints <= 0)
        {
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            return std::vector<std::int32_t>(cells, UNIFIED_PROD_UNREACHABLE_TURNS);
        }
        return Coordinator::buildReverseTurnSteppedTurns(
            m_input.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange, movementPoints);
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildForwardDistances(int gridId, TilePoint origin) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()))
        {
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            return std::vector<std::int32_t>(cells, std::numeric_limits<std::int32_t>::max());
        }
        return computeForwardDistances(m_input.grids[static_cast<std::size_t>(gridId)], origin);
    }

    const std::vector<std::int32_t> * UnifiedProductionModel::getTileForward(int gridId, TilePoint origin) const
    {
        if (!m_fast || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || origin == INVALID_TILE)
            return nullptr;
        const ProdTileKey key{gridId, origin.x, origin.y};
        auto & tfc = m_fast->sc->tileForwardCost;
        if (const auto it = tfc.find(key); it != tfc.end())
            return &it->second;
        if (m_fast->isParallelWorker || m_fast->sc->frozen)
        {
            auto & wMap = m_fast->workerTileForwardCost;
            auto wit = wMap.find(key);
            if (wit == wMap.end())
                wit = wMap.emplace(key, buildForwardDistances(gridId, origin)).first;
            return &wit->second;
        }
        auto it = tfc.emplace(key, buildForwardDistances(gridId, origin)).first;
        return &it->second;
    }

    const std::vector<std::int32_t> * UnifiedProductionModel::getSiteForward(int gridId, int siteIdx) const
    {
        if (!m_fast || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) ||
            siteIdx < 0 || siteIdx >= static_cast<int>(m_input.sites.size()))
            return nullptr;
        if (m_fast->isParallelWorker || m_fast->sc->frozen)
        {
            const auto & gridTable = m_fast->sc->siteForwardByGrid[static_cast<std::size_t>(gridId)];
            if (static_cast<std::size_t>(siteIdx) < gridTable.size() &&
                !gridTable[static_cast<std::size_t>(siteIdx)].empty())
            {
                return &gridTable[static_cast<std::size_t>(siteIdx)];
            }
            return getTileForward(gridId, m_input.sites[static_cast<std::size_t>(siteIdx)].tile);
        }
        auto & gridTable = m_fast->sc->siteForwardByGrid[static_cast<std::size_t>(gridId)];
        if (gridTable.empty())
            gridTable.resize(m_input.sites.size());
        auto & vec = gridTable[static_cast<std::size_t>(siteIdx)];
        if (vec.empty())
        {
            const std::vector<std::int32_t> * cached = getTileForward(gridId, m_input.sites[static_cast<std::size_t>(siteIdx)].tile);
            if (cached != nullptr)
                vec = *cached;
        }
        return vec.empty() ? nullptr : &vec;
    }

    const std::vector<std::int32_t> * UnifiedProductionModel::getTurnSteppedTurns(
        int gridId, TilePoint origin, std::int32_t movementPoints) const
    {
        if (!m_fast || movementPoints <= 0 || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()))
            return nullptr;
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (!grid.onGrid(origin.x, origin.y))
            return nullptr;
        const TurnSteppedKey tsKey{gridId, origin.x, origin.y, movementPoints};
        auto & tsMap = m_fast->sc->turnSteppedTurns;
        if (const auto it = tsMap.find(tsKey); it != tsMap.end())
            return &it->second;
        if (m_fast->isParallelWorker || m_fast->sc->frozen)
        {
            auto & wMap = m_fast->workerTurnSteppedTurns;
            auto wit = wMap.find(tsKey);
            if (wit == wMap.end())
                wit = wMap.emplace(tsKey, buildTurnSteppedTurns(grid, origin, movementPoints)).first;
            return &wit->second;
        }
        auto it = tsMap.emplace(tsKey, buildTurnSteppedTurns(grid, origin, movementPoints)).first;
        return &it->second;
    }

    std::int32_t UnifiedProductionModel::exactMoveTurns(
        int gridId, TilePoint origin, std::size_t destCell, std::int32_t movementPoints,
        const std::vector<std::int32_t> * linearFwd) const
    {
        if (movementPoints <= 0 || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) ||
            origin == INVALID_TILE)
        {
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (grid.maxEdgeCost() > 1)
        {
            const auto * ts = getTurnSteppedTurns(gridId, origin, movementPoints);
            return (ts != nullptr && destCell < ts->size()) ? (*ts)[destCell] : UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto * fwd = linearFwd != nullptr ? linearFwd : getTileForward(gridId, origin);
        if (fwd == nullptr || destCell >= fwd->size() || (*fwd)[destCell] >= std::numeric_limits<std::int32_t>::max())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t c = (*fwd)[destCell];
        return c == 0 ? 0 : (c + movementPoints - 1) / movementPoints;
    }

    std::int32_t UnifiedProductionModel::exactMoveTurnsToRing(
        int gridId, TilePoint origin, TilePoint target, std::int32_t minRange, std::int32_t maxRange,
        std::int32_t movementPoints, const ProductionUnitTemplate * optSpatialTmpl,
        const std::vector<std::int32_t> * linearFwd) const
    {
        if (movementPoints <= 0 || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) ||
            origin == INVALID_TILE || target == INVALID_TILE)
        {
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const bool hasSpatial = optSpatialTmpl != nullptr && !optSpatialTmpl->tileMaxRange.empty();
        const std::int32_t minR = std::max<std::int32_t>(0, minRange);
        const std::int32_t maxR = std::max(minR, maxRange);
        const std::int32_t scanMaxR = hasSpatial ? std::max(maxR, optSpatialTmpl->maxPossibleRange) : maxR;
        const int x0 = std::max(0, target.x - scanMaxR);
        const int x1 = std::min(m_input.width - 1, target.x + scanMaxR);
        const int y0 = std::max(0, target.y - scanMaxR);
        const int y1 = std::min(m_input.height - 1, target.y + scanMaxR);
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (grid.maxEdgeCost() > 1)
        {
            const auto * ts = getTurnSteppedTurns(gridId, origin, movementPoints);
            if (ts == nullptr || ts->empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const int d = manhattanDistance({x, y}, target);
                    const auto [sqMinR, sqMaxR] = hasSpatial
                        ? templateRangeAt(*optSpatialTmpl, {x, y}) : std::pair{minR, maxR};
                    if (d < sqMinR || d > sqMaxR)
                        continue;
                    const std::size_t idx =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(x);
                    if (idx < ts->size() && (*ts)[idx] < bestT)
                        bestT = (*ts)[idx];
                }
            }
            return bestT;
        }
        const auto * fwd = linearFwd != nullptr ? linearFwd : getTileForward(gridId, origin);
        if (fwd == nullptr || fwd->empty())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, target);
                const auto [sqMinR, sqMaxR] = hasSpatial
                    ? templateRangeAt(*optSpatialTmpl, {x, y}) : std::pair{minR, maxR};
                if (d < sqMinR || d > sqMaxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd->size() && (*fwd)[idx] < bestC)
                    bestC = (*fwd)[idx];
            }
        }
        if (bestC == std::numeric_limits<std::int32_t>::max())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return bestC == 0 ? 0 : (bestC + movementPoints - 1) / movementPoints;
    }

    std::int32_t UnifiedProductionModel::computeGridCorridorMinCut(
        const MobilityCostGrid & grid, std::span<const TilePoint> sources, std::span<const TilePoint> sinks)
    {
        const int width = grid.width();
        const int height = grid.height();
        if (width <= 0 || height <= 0 || (width == 1 && height == 1) || sources.empty() || sinks.empty())
            return 0;
        const std::size_t cells = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        const auto cellOf = [width](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
        };
        std::vector<std::uint8_t> passable(cells, 0);
        bool allPassable = true;
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                if (grid.tileEnterable(x, y))
                    passable[cellOf({x, y})] = 1;
                else
                    allPassable = false;
            }
        }
        // An obstacle-free grid (e.g. Air over the whole map or open sea) has no interior terrain chokepoint.
        if (allPassable)
            return 0;
        static constexpr std::size_t NODE_STRIDE = 2;
        const std::size_t dirCount = ENTRY_DIRECTIONS.size();
        std::vector<int> oppDir(dirCount, 0);
        for (std::size_t di = 0; di < dirCount; ++di)
        {
            const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
            for (std::size_t dj = 0; dj < dirCount; ++dj)
            {
                const StepVector oSt = entryStep(ENTRY_DIRECTIONS[dj]);
                if (oSt.dx == -st.dx && oSt.dy == -st.dy)
                {
                    oppDir[di] = static_cast<int>(dj);
                    break;
                }
            }
        }
        std::vector<std::uint8_t> baseSrc(cells, 0);
        std::vector<std::uint8_t> baseSnk(cells, 0);
        for (const TilePoint t : sources)
        {
            if (grid.onGrid(t.x, t.y) && passable[cellOf(t)] != 0)
                baseSrc[cellOf(t)] = 1;
        }
        for (const TilePoint t : sinks)
        {
            if (grid.onGrid(t.x, t.y) && passable[cellOf(t)] != 0 && baseSrc[cellOf(t)] == 0)
                baseSnk[cellOf(t)] = 1;
        }
        std::int32_t capSrc0 = 0;
        std::int32_t capSnk0 = 0;
        bool directAdj0 = false;
        const std::int32_t cut0 = runVertexDinicFlow(
            grid, width, height, cells, passable, dirCount, oppDir,
            baseSrc, baseSnk, capSrc0, capSnk0, directAdj0);
        if (directAdj0 || cut0 <= 0)
            return 0;
        if (cut0 == 1 || cut0 < std::min(capSrc0, capSnk0))
            return cut0;
        // Expand each side by 1 safe ring so single-tile perimeter degree never masquerades as a narrow choke on an open plain.
        std::vector<std::uint8_t> expSrc = baseSrc;
        std::vector<std::uint8_t> expSnk = baseSnk;
        expandSafeCorridorRing(width, height, passable, baseSrc, baseSnk, expSrc);
        expandSafeCorridorRing(width, height, passable, baseSnk, baseSrc, expSnk);
        std::int32_t capSrc1 = 0;
        std::int32_t capSnk1 = 0;
        bool directAdj1 = false;
        const std::int32_t cut1 = runVertexDinicFlow(
            grid, width, height, cells, passable, dirCount, oppDir,
            expSrc, expSnk, capSrc1, capSnk1, directAdj1);
        if (directAdj1 || cut1 <= 0)
            return 0;
        if (cut1 < std::min(capSrc1, capSnk1))
            return cut1;
        return 0;
    }

    std::int32_t UnifiedProductionModel::travelTurnsSiteToProp(int siteIdx, int propIdx, const ProductionUnitTemplate & tmpl) const
    {
        if (tmpl.movementPoints <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_input.grids.size() &&
            siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_input.sites.size() &&
            propIdx >= 0 && static_cast<std::size_t>(propIdx) < m_input.properties.size())
        {
            const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
            if (grid.maxEdgeCost() > 1)
            {
                const TilePoint sTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
                const TilePoint pTile = m_input.properties[static_cast<std::size_t>(propIdx)].tile;
                if (grid.onGrid(sTile.x, sTile.y) && grid.onGrid(pTile.x, pTile.y))
                {
                    if (const auto * turns = getTurnSteppedTurns(tmpl.gridId, sTile, tmpl.movementPoints))
                    {
                        const std::size_t idx =
                            static_cast<std::size_t>(pTile.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(pTile.x);
                        return idx < turns->size() ? (*turns)[idx] : UNIFIED_PROD_UNREACHABLE_TURNS;
                    }
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                }
            }
        }
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->siteToPropByGrid.size())
        {
            const auto & gridTable = m_fast->sc->siteToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
            if (siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < gridTable.size() &&
                propIdx >= 0 && static_cast<std::size_t>(propIdx) < gridTable[static_cast<std::size_t>(siteIdx)].size())
            {
                const std::int32_t cost = gridTable[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(propIdx)];
                if (cost == std::numeric_limits<std::int32_t>::max())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    std::int32_t UnifiedProductionModel::travelTurnsPropToProp(int pA, int pB, const ProductionUnitTemplate & tmpl) const
    {
        if (tmpl.movementPoints <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_input.grids.size() &&
            pA >= 0 && static_cast<std::size_t>(pA) < m_input.properties.size() &&
            pB >= 0 && static_cast<std::size_t>(pB) < m_input.properties.size())
        {
            const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
            if (grid.maxEdgeCost() > 1)
            {
                const TilePoint aTile = m_input.properties[static_cast<std::size_t>(pA)].tile;
                const TilePoint bTile = m_input.properties[static_cast<std::size_t>(pB)].tile;
                if (grid.onGrid(aTile.x, aTile.y) && grid.onGrid(bTile.x, bTile.y))
                {
                    if (const auto * turns = getTurnSteppedTurns(tmpl.gridId, aTile, tmpl.movementPoints))
                    {
                        const std::size_t idx =
                            static_cast<std::size_t>(bTile.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(bTile.x);
                        return idx < turns->size() ? (*turns)[idx] : UNIFIED_PROD_UNREACHABLE_TURNS;
                    }
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                }
            }
        }
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->propToPropByGrid.size())
        {
            const auto & gridTable = m_fast->sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
            if (pA >= 0 && static_cast<std::size_t>(pA) < gridTable.size() &&
                pB >= 0 && static_cast<std::size_t>(pB) < gridTable[static_cast<std::size_t>(pA)].size())
            {
                const std::int32_t cost = gridTable[static_cast<std::size_t>(pA)][static_cast<std::size_t>(pB)];
                if (cost == std::numeric_limits<std::int32_t>::max())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    MilliFunds UnifiedProductionModel::propertyStreamValue(const ProductionCapturableProperty & prop, std::int32_t ownTurn) const
    {
        if (ownTurn >= m_input.horizonTurns)
            return 0;
        if (m_fast && ownTurn >= 0 && !m_input.properties.empty())
        {
            const auto & snap = m_fast->snap();
            if (snap.propStreamHorizon == m_input.horizonTurns)
            {
                const auto * base = m_input.properties.data();
                if (&prop >= base && &prop < base + m_input.properties.size())
                {
                    const std::size_t pi = static_cast<std::size_t>(&prop - base);
                    const std::size_t idx =
                        pi * static_cast<std::size_t>(snap.propStreamHorizon) + static_cast<std::size_t>(ownTurn);
                    if (idx < snap.propStreamByTurn.size())
                        return snap.propStreamByTurn[idx];
                }
            }
        }
        MilliFunds total = 0;
        const MilliFunds swingPerTurn = propertyIncomeSwingPerTurn(prop);
        if (swingPerTurn > 0)
        {
            const std::int32_t ownedTurns = std::max<std::int32_t>(0, m_input.horizonTurns - ownTurn);
            const MilliFunds rawStream = static_cast<MilliFunds>(ownedTurns) * swingPerTurn;
            total += scalePaybackToRelevanceHorizon(rawStream, m_input.horizonTurns);
        }
        total += combatBonusCaptureValue(prop.tile, ownTurn, m_input.horizonTurns);
        if (prop.owner == OwnerSign::Neutral && prop.enemyCapperTurn < m_input.horizonTurns &&
            ownTurn <= prop.enemyCapperTurn)
        {
            total += combatBonusCaptureValue(prop.tile, prop.enemyCapperTurn, m_input.horizonTurns, true, false);
        }
        total += siteCaptureProductionSurplus(prop.tile, ownTurn, m_input.horizonTurns);
        return total;
    }

    std::int32_t UnifiedProductionModel::effectiveDirectVehicles() const
    {
        if (m_input.friendlyDirectVehicleCount > 0)
            return m_input.friendlyDirectVehicleCount;
        if (m_input.friendlyDirectCapital > 0)
            return std::max<std::int32_t>(1, m_input.friendlyCombatUnitCount - m_input.friendlyIndirectCount);
        return 0;
    }

    UnifiedProductionModel::ScreenInventory UnifiedProductionModel::initialScreens() const
    {
        return {effectiveScreenBodies(), m_input.friendlyVehicleScreens};
    }

    std::int32_t UnifiedProductionModel::effectiveScreenBodies() const
    {
        if (m_input.friendlyScreenBodies > 0)
            return m_input.friendlyScreenBodies;
        std::int32_t nonVehicleBlockers = 0;
        for (const auto & fu : m_input.friendlyCombatUnits)
        {
            if (fu.liveCapital > 0 && !fu.ignoresCollision && !fu.canCapture &&
                isAirUnitType(fu.unitType, fu.bypassesGroundDefense) &&
                fu.canMoveAndFire && fu.movementPoints > 0)
            {
                ++nonVehicleBlockers;
            }
        }
        if (nonVehicleBlockers > 0)
            return nonVehicleBlockers;
        if (m_input.friendlyCapperCount > 0 || m_input.friendlyDirectVehicleCount > 0)
            return 0;
        if (m_input.friendlyDirectCapital > 0)
        {
            if (m_input.enemyDirectCapital > 0)
            {
                const MilliFunds unitRef = std::max<MilliFunds>(
                    1, m_input.enemyDirectCapital / std::max<std::int32_t>(1, effectiveEnemyDirectCount()));
                return static_cast<std::int32_t>(
                    std::max<MilliFunds>(1, (m_input.friendlyDirectCapital + unitRef - 1) / unitRef));
            }
            return std::max<std::int32_t>(1, m_input.friendlyCombatUnitCount);
        }
        return 0;
    }

    std::int32_t UnifiedProductionModel::enemyCorridorWidth(std::size_t ei) const
    {
        if (m_fast && ei < m_fast->enemyCorridorWidthByEnemy.size())
            return m_fast->enemyCorridorWidthByEnemy[ei];
        return 0;
    }

    bool UnifiedProductionModel::enemyBlockedByScreenWall(
        std::size_t ei, std::int32_t availBodies, bool hasDirectParity, std::int32_t domainFrontSlots) const
    {
        if (ei >= m_input.enemies.size())
            return false;
        const auto & enemy = m_input.enemies[ei];
        if (enemy.ignoresCollision || enemy.maxRange > 1)
            return false;
        const bool enemyAir = isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen);
        if (enemyAir && enemy.gridId < 0)
            return false;
        const std::int32_t eWidth = enemyCorridorWidth(ei);
        if (eWidth > 0)
        {
            std::int32_t effBodies = availBodies;
            if (enemyAir && domainFrontSlots > 0 && domainFrontSlots < eWidth)
            {
                // Ground-only bodies cannot cover air/sea tiles beyond the land choke; only air-capable blockers can.
                std::int32_t airBlockers = 0;
                for (const auto & fu : m_input.friendlyCombatUnits)
                {
                    if (fu.liveCapital > 0 && !fu.ignoresCollision &&
                        isAirUnitType(fu.unitType, fu.bypassesGroundDefense) &&
                        fu.canMoveAndFire && fu.movementPoints > 0)
                    {
                        ++airBlockers;
                    }
                }
                const std::int32_t groundOnly = std::max<std::int32_t>(0, availBodies - airBlockers);
                effBodies = airBlockers + std::min(groundOnly, domainFrontSlots);
            }
            return effBodies >= eWidth ||
                (hasDirectParity && !enemyAir && domainFrontSlots > 0 && eWidth <= domainFrontSlots);
        }
        return hasDirectParity && !enemyAir;
    }

    std::int32_t UnifiedProductionModel::enemyAttackTurnsToTile(std::size_t ei, TilePoint target) const
    {
        if (ei >= m_input.enemies.size() || target == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && ei < m_fast->sc->enemyAttackTurnsGrid.size())
        {
            const auto & g = m_fast->sc->enemyAttackTurnsGrid[ei];
            if (!g.empty() && target.x >= 0 && target.x < m_input.width &&
                target.y >= 0 && target.y < m_input.height)
            {
                return g[static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_input.width) +
                         static_cast<std::size_t>(target.x)];
            }
            if (g.empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto & e = m_input.enemies[ei];
        if (e.tile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t minR = std::max<std::int32_t>(1, e.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, e.maxRange);
        const int md = manhattanDistance(e.tile, target);
        if (md >= minR && md <= maxR)
            return e.spawnDelayTurns;
        if (!e.canMoveAndFire || e.movementPoints <= 0 ||
            ei >= m_enemyForwardCost.size() || m_enemyForwardCost[ei].empty())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        int eGridId = m_input.grids.empty() ? -1 : 0;
        if (e.gridId >= 0 && e.gridId < static_cast<int>(m_input.grids.size()))
            eGridId = e.gridId;
        const std::int32_t mt = exactMoveTurnsToRing(
            eGridId, e.tile, target, minR, maxR, e.movementPoints, nullptr, &m_enemyForwardCost[ei]);
        if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return e.spawnDelayTurns + mt;
    }

    TilePoint UnifiedProductionModel::bestFiringSquareToEnemy(int siteIdx, bool fromSite, TilePoint fromTile,
                                  const ProductionUnitTemplate & tmpl, std::size_t enemyIdx) const
    {
        if (enemyIdx >= m_input.enemies.size())
            return INVALID_TILE;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE)
            return INVALID_TILE;
        const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()))
            ? tmpl.gridId : -1;
        if (effGrid < 0)
            return INVALID_TILE;
        const std::vector<std::int32_t> * fwdPtr = fromSite ? getSiteForward(effGrid, siteIdx) : nullptr;
        if (fwdPtr == nullptr && fromTile != INVALID_TILE)
            fwdPtr = getTileForward(effGrid, fromTile);
        if (fwdPtr == nullptr || fwdPtr->empty())
            return INVALID_TILE;
        const auto & fwd = *fwdPtr;
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
        const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
        const int x0 = std::max(0, enemyTile.x - scanMaxR);
        const int x1 = std::min(m_input.width - 1, enemyTile.x + scanMaxR);
        const int y0 = std::max(0, enemyTile.y - scanMaxR);
        const int y1 = std::min(m_input.height - 1, enemyTile.y + scanMaxR);
        std::int32_t bestCost = std::numeric_limits<std::int32_t>::max();
        TilePoint bestTile = INVALID_TILE;
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, enemyTile);
                const auto [sqMinR, sqMaxR] = hasSpatialRange ? templateRangeAt(tmpl, {x, y}) : std::pair{minR, maxR};
                if (d < sqMinR || d > sqMaxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd.size() && fwd[idx] < bestCost)
                {
                    bestCost = fwd[idx];
                    bestTile = {x, y};
                }
            }
        }
        return bestTile;
    }

    std::int32_t UnifiedProductionModel::siteToSiteAttackTurns(int fromSiteIdx, int toSiteIdx,
                                    const ProductionUnitTemplate & unitTmpl) const
    {
        if (unitTmpl.movementPoints <= 0 ||
            fromSiteIdx < 0 || fromSiteIdx >= static_cast<int>(m_input.sites.size()) ||
            toSiteIdx < 0 || toSiteIdx >= static_cast<int>(m_input.sites.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint fromTile = m_input.sites[static_cast<std::size_t>(fromSiteIdx)].tile;
        const TilePoint targetTile = m_input.sites[static_cast<std::size_t>(toSiteIdx)].tile;
        if (fromTile == INVALID_TILE || targetTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::vector<std::int32_t> * fwdPtr = getSiteForward(unitTmpl.gridId, fromSiteIdx);
        const std::int32_t minR = std::max<std::int32_t>(1, unitTmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, unitTmpl.maxRange);
        const std::int32_t moveTurns = exactMoveTurnsToRing(
            unitTmpl.gridId, fromTile, targetTile, minR, maxR, unitTmpl.movementPoints,
            !unitTmpl.tileMaxRange.empty() ? &unitTmpl : nullptr, fwdPtr);
        if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return moveTurns + ((!unitTmpl.canMoveAndFire && moveTurns > 0) ? 1 : 0);
    }

    std::int32_t UnifiedProductionModel::effectiveEnemyDirectCount() const
    {
        if (m_input.enemyDirectCount > 0)
            return m_input.enemyDirectCount;
        std::int32_t count = 0;
        for (const auto & e : m_input.enemies)
        {
            if (e.hp > 0.0 && e.canMoveAndFire)
                ++count;
        }
        return count;
    }

    std::int32_t UnifiedProductionModel::moveTurnsSiteToEnemy(int siteIdx, const ProductionUnitTemplate & tmpl,
                                  std::size_t enemyIdx) const
    {
        if (tmpl.movementPoints <= 0 || enemyIdx >= m_input.enemies.size() ||
            siteIdx < 0 || siteIdx >= static_cast<int>(m_input.sites.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (siteTile == INVALID_TILE || enemyTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::vector<std::int32_t> * fwdPtr = getSiteForward(tmpl.gridId, siteIdx);
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        return exactMoveTurnsToRing(
            tmpl.gridId, siteTile, enemyTile, minR, maxR, tmpl.movementPoints,
            !tmpl.tileMaxRange.empty() ? &tmpl : nullptr, fwdPtr);
    }

    std::pair<std::int32_t, TilePoint> UnifiedProductionModel::tileToEnemyMoveAndSquare(
        TilePoint origin, const ProductionUnitTemplate & tmpl, std::size_t enemyIdx,
        const std::vector<std::int32_t> * preloadedFwd) const
    {
        if (tmpl.movementPoints <= 0 || enemyIdx >= m_input.enemies.size())
            return {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE};
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE || tmpl.gridId < 0 ||
            tmpl.gridId >= static_cast<int>(m_input.grids.size()) ||
            origin.x < 0 || origin.x >= m_input.width || origin.y < 0 || origin.y >= m_input.height)
            return {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE};
        const std::vector<std::int32_t> * fwdPtr =
            preloadedFwd != nullptr ? preloadedFwd : getTileForward(tmpl.gridId, origin);
        if (fwdPtr == nullptr || fwdPtr->empty())
            return {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE};
        const auto & fwd = *fwdPtr;
        const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
        const std::vector<std::int32_t> * tsPtr =
            grid.maxEdgeCost() > 1 ? getTurnSteppedTurns(tmpl.gridId, origin, tmpl.movementPoints) : nullptr;
        const bool originEnterable = grid.tileEnterable(origin.x, origin.y);
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
        const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
        return findBestEnemyApproachSquare(
            origin, enemyTile, tmpl, fwd, tsPtr, originEnterable, minR, maxR, hasSpatialRange, scanMaxR);
    }

    std::int32_t UnifiedProductionModel::moveTurnsTileToEnemy(TilePoint origin, const ProductionUnitTemplate & tmpl,
                                  std::size_t enemyIdx) const
    {
        return tileToEnemyMoveAndSquare(origin, tmpl, enemyIdx).first;
    }

} // namespace Coordinator
