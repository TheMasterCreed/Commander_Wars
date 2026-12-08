#include "ai/coordinator/unifiedproduction_internal.h"
#include <bit>
#include <deque>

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

        struct DinicFrame
        {
            std::size_t state{0};
            int chosenArc{-1};
            std::size_t nextState{0};
        };

        struct DinicWorkspace
        {
            static constexpr std::size_t NODE_STRIDE = 2;
            const MobilityCostGrid & grid;
            int width{0};
            int height{0};
            std::size_t cells{0};
            std::span<const std::uint8_t> passable;
            std::size_t dirCount{0};
            std::span<const int> oppDir;
            std::span<const std::uint8_t> inSource;
            std::span<const std::uint8_t> inSink;
            std::span<const std::size_t> sourceCells;
            std::vector<int> vFlow;
            std::vector<int> eFlow;
            std::vector<std::int32_t> level;
            std::vector<std::uint32_t> levelGen;
            std::vector<int> curArc;
            std::vector<std::uint32_t> curArcGen;
            std::vector<std::size_t> bfsQueue;
            std::vector<DinicFrame> dfsStack;
        };

        std::optional<std::size_t> nextDinicResidualTarget(
            const DinicWorkspace & dw, std::size_t u, bool isOut, int arc, bool allowResidualBack)
        {
            const int ux = static_cast<int>(u % static_cast<std::size_t>(dw.width));
            const int uy = static_cast<int>(u / static_cast<std::size_t>(dw.width));
            if (arc == 0)
            {
                if (dw.inSource[u] != 0)
                    return std::nullopt;
                if (!isOut && dw.vFlow[u] == 0)
                    return u * DinicWorkspace::NODE_STRIDE + 1;
                if (isOut && dw.vFlow[u] == 1)
                    return u * DinicWorkspace::NODE_STRIDE;
                return std::nullopt;
            }
            const std::size_t di = static_cast<std::size_t>(arc - 1);
            const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
            const int nx = ux + st.dx;
            const int ny = uy + st.dy;
            if (nx < 0 || nx >= dw.width || ny < 0 || ny >= dw.height)
                return std::nullopt;
            const std::size_t nb =
                static_cast<std::size_t>(ny) * static_cast<std::size_t>(dw.width) +
                static_cast<std::size_t>(nx);
            if (dw.passable[nb] == 0)
                return std::nullopt;
            if (!isOut)
            {
                if (!allowResidualBack)
                    return std::nullopt;
                const int dirWToU = dw.oppDir[di];
                if (dw.eFlow[nb * dw.dirCount + static_cast<std::size_t>(dirWToU)] != 1)
                    return std::nullopt;
                return nb * DinicWorkspace::NODE_STRIDE + 1;
            }
            if (dw.grid.uncheckedCost(nb, ENTRY_DIRECTIONS[di]) == IMPASSABLE_COST)
                return std::nullopt;
            if (dw.eFlow[u * dw.dirCount + di] >= 1)
                return std::nullopt;
            return nb * DinicWorkspace::NODE_STRIDE;
        }

        std::int32_t runDinicLevelBfs(DinicWorkspace & dw, std::uint32_t dinicGen)
        {
            dw.bfsQueue.clear();
            for (const std::size_t u : dw.sourceCells)
            {
                const std::size_t outNode = u * DinicWorkspace::NODE_STRIDE + 1;
                dw.levelGen[outNode] = dinicGen;
                dw.level[outNode] = 0;
                dw.bfsQueue.push_back(outNode);
            }
            std::int32_t sinkLevel = std::numeric_limits<std::int32_t>::max();
            const int totalArcs = static_cast<int>(dw.dirCount) + 1;
            for (std::size_t qi = 0; qi < dw.bfsQueue.size(); ++qi)
            {
                const std::size_t state = dw.bfsQueue[qi];
                const std::int32_t curL = dw.level[state];
                if (curL >= sinkLevel)
                    break;
                const std::size_t u = state / DinicWorkspace::NODE_STRIDE;
                const bool isOut = (state % DinicWorkspace::NODE_STRIDE) == 1;
                if (!isOut && dw.inSink[u] != 0)
                {
                    sinkLevel = curL;
                    continue;
                }
                for (int arc = 0; arc < totalArcs; ++arc)
                {
                    const auto nextNode = nextDinicResidualTarget(dw, u, isOut, arc, true);
                    if (!nextNode.has_value() || dw.levelGen[*nextNode] == dinicGen)
                        continue;
                    dw.levelGen[*nextNode] = dinicGen;
                    dw.level[*nextNode] = curL + 1;
                    dw.bfsQueue.push_back(*nextNode);
                    const std::size_t nbU = *nextNode / DinicWorkspace::NODE_STRIDE;
                    const bool nbIsOut = (*nextNode % DinicWorkspace::NODE_STRIDE) == 1;
                    if (!nbIsOut && dw.inSink[nbU] != 0 && curL + 1 < sinkLevel)
                        sinkLevel = curL + 1;
                }
            }
            return sinkLevel;
        }

        void augmentDinicStackPath(DinicWorkspace & dw)
        {
            for (std::size_t fi = 0; fi + 1 < dw.dfsStack.size(); ++fi)
            {
                const auto & pf = dw.dfsStack[fi];
                const std::size_t pu = pf.state / DinicWorkspace::NODE_STRIDE;
                const bool pOut = (pf.state % DinicWorkspace::NODE_STRIDE) == 1;
                const std::size_t nu = pf.nextState / DinicWorkspace::NODE_STRIDE;
                if (pf.chosenArc == 0)
                {
                    dw.vFlow[pu] = pOut ? 0 : 1;
                    continue;
                }
                const std::size_t di = static_cast<std::size_t>(pf.chosenArc - 1);
                const std::size_t opp = static_cast<std::size_t>(dw.oppDir[di]);
                if (!pOut)
                {
                    --dw.eFlow[nu * dw.dirCount + opp];
                    ++dw.eFlow[pu * dw.dirCount + di];
                }
                else
                {
                    ++dw.eFlow[pu * dw.dirCount + di];
                    --dw.eFlow[nu * dw.dirCount + opp];
                }
            }
        }

        bool tryAdvanceDinicFrame(
            DinicWorkspace & dw, std::uint32_t dinicGen, std::int32_t sinkLevel, int totalArcs)
        {
            auto & frame = dw.dfsStack.back();
            const std::size_t state = frame.state;
            if (dw.curArcGen[state] != dinicGen)
            {
                dw.curArcGen[state] = dinicGen;
                dw.curArc[state] = 0;
            }
            const std::int32_t nextL = dw.level[state] + 1;
            if (nextL > sinkLevel)
                return false;
            const std::size_t u = state / DinicWorkspace::NODE_STRIDE;
            const bool isOut = (state % DinicWorkspace::NODE_STRIDE) == 1;
            int & arc = dw.curArc[state];
            while (arc < totalArcs)
            {
                const auto nextNode = nextDinicResidualTarget(dw, u, isOut, arc, true);
                if (nextNode.has_value() && dw.levelGen[*nextNode] == dinicGen && dw.level[*nextNode] == nextL)
                {
                    frame.chosenArc = arc;
                    frame.nextState = *nextNode;
                    dw.dfsStack.push_back({*nextNode, -1, 0});
                    return true;
                }
                ++arc;
            }
            return false;
        }

        std::int32_t runDinicBlockingDfs(DinicWorkspace & dw, std::uint32_t dinicGen, std::int32_t sinkLevel)
        {
            std::int32_t phaseFlow = 0;
            const int totalArcs = static_cast<int>(dw.dirCount) + 1;
            for (const std::size_t srcU : dw.sourceCells)
            {
                const std::size_t rootState = srcU * DinicWorkspace::NODE_STRIDE + 1;
                while (true)
                {
                    dw.dfsStack.clear();
                    dw.dfsStack.push_back({rootState, -1, 0});
                    bool augmented = false;
                    while (!dw.dfsStack.empty())
                    {
                        const std::size_t state = dw.dfsStack.back().state;
                        const std::size_t u = state / DinicWorkspace::NODE_STRIDE;
                        const bool isOut = (state % DinicWorkspace::NODE_STRIDE) == 1;
                        if (!isOut && dw.inSink[u] != 0)
                        {
                            augmentDinicStackPath(dw);
                            ++phaseFlow;
                            augmented = true;
                            break;
                        }
                        if (!tryAdvanceDinicFrame(dw, dinicGen, sinkLevel, totalArcs))
                        {
                            dw.curArc[state] = totalArcs;
                            dw.dfsStack.pop_back();
                            if (!dw.dfsStack.empty())
                                ++dw.curArc[dw.dfsStack.back().state];
                        }
                    }
                    if (!augmented)
                        break;
                }
            }
            return phaseFlow;
        }

        bool accumulateDinicSourceNeighbors(
            const MobilityCostGrid & grid, int width, int height,
            std::span<const std::uint8_t> passable, std::size_t dirCount,
            const std::vector<std::uint8_t> & inSource, const std::vector<std::uint8_t> & inSink,
            std::size_t u, std::vector<std::uint8_t> & srcNeighborMark, std::int32_t & capSrcOut)
        {
            const int ux = static_cast<int>(u % static_cast<std::size_t>(width));
            const int uy = static_cast<int>(u / static_cast<std::size_t>(width));
            for (std::size_t di = 0; di < dirCount; ++di)
            {
                const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                const int vx = ux + st.dx;
                const int vy = uy + st.dy;
                if (vx < 0 || vx >= width || vy < 0 || vy >= height)
                    continue;
                const std::size_t v = static_cast<std::size_t>(vy) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(vx);
                if (passable[v] == 0 || grid.uncheckedCost(v, ENTRY_DIRECTIONS[di]) == IMPASSABLE_COST)
                    continue;
                if (inSink[v] != 0)
                    return true;
                if (inSource[v] == 0 && srcNeighborMark[v] == 0)
                {
                    srcNeighborMark[v] = 1;
                    ++capSrcOut;
                }
            }
            return false;
        }

        void accumulateDinicSinkNeighbors(
            const MobilityCostGrid & grid, int width, int height,
            std::span<const std::uint8_t> passable, std::size_t dirCount, std::span<const int> oppDir,
            const std::vector<std::uint8_t> & inSource, const std::vector<std::uint8_t> & inSink,
            std::size_t u, std::vector<std::uint8_t> & snkNeighborMark, std::int32_t & capSnkOut)
        {
            const int ux = static_cast<int>(u % static_cast<std::size_t>(width));
            const int uy = static_cast<int>(u / static_cast<std::size_t>(width));
            for (std::size_t di = 0; di < dirCount; ++di)
            {
                const StepVector st = entryStep(ENTRY_DIRECTIONS[di]);
                const int wx = ux + st.dx;
                const int wy = uy + st.dy;
                if (wx < 0 || wx >= width || wy < 0 || wy >= height)
                    continue;
                const std::size_t w = static_cast<std::size_t>(wy) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(wx);
                if (passable[w] == 0 || inSource[w] != 0 || inSink[w] != 0)
                    continue;
                const int dirWToU = oppDir[di];
                if (grid.uncheckedCost(u, ENTRY_DIRECTIONS[static_cast<std::size_t>(dirWToU)]) == IMPASSABLE_COST)
                    continue;
                if (snkNeighborMark[w] == 0)
                {
                    snkNeighborMark[w] = 1;
                    ++capSnkOut;
                }
            }
        }

        std::int32_t runVertexDinicFlow(
            const MobilityCostGrid & grid, int width, int height, std::size_t cells,
            std::span<const std::uint8_t> passable, std::size_t dirCount, std::span<const int> oppDir,
            const std::vector<std::uint8_t> & inSource, const std::vector<std::uint8_t> & inSink,
            std::int32_t & capSrcOut, std::int32_t & capSnkOut, bool & directAdjOut)
        {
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
                if (inSource[u] != 0 &&
                    accumulateDinicSourceNeighbors(
                        grid, width, height, passable, dirCount, inSource, inSink, u, srcNeighborMark, capSrcOut))
                {
                    directAdjOut = true;
                    return 0;
                }
                if (inSource[u] == 0 && inSink[u] != 0)
                {
                    accumulateDinicSinkNeighbors(
                        grid, width, height, passable, dirCount, oppDir, inSource, inSink, u, snkNeighborMark, capSnkOut);
                }
            }
            if (capSrcOut <= 0 || capSnkOut <= 0)
                return 0;
            const std::size_t nodeCount = cells * DinicWorkspace::NODE_STRIDE;
            DinicWorkspace dw{
                grid, width, height, cells, passable, dirCount, oppDir, inSource, inSink, sourceCells,
                std::vector<int>(cells, 0),
                std::vector<int>(cells * dirCount, 0),
                std::vector<std::int32_t>(nodeCount, 0),
                std::vector<std::uint32_t>(nodeCount, 0),
                std::vector<int>(nodeCount, 0),
                std::vector<std::uint32_t>(nodeCount, 0),
                {},
                {}};
            dw.bfsQueue.reserve(nodeCount);
            dw.dfsStack.reserve(nodeCount);
            std::uint32_t dinicGen = 0;
            std::int32_t flow = 0;
            while (true)
            {
                if (++dinicGen == 0)
                {
                    std::ranges::fill(dw.levelGen, 0);
                    std::ranges::fill(dw.curArcGen, 0);
                    dinicGen = 1;
                }
                const std::int32_t sinkLevel = runDinicLevelBfs(dw, dinicGen);
                if (sinkLevel == std::numeric_limits<std::int32_t>::max())
                    break;
                flow += runDinicBlockingDfs(dw, dinicGen, sinkLevel);
            }
            return flow;
        }
    } // namespace

    bool UnifiedProductionModel::tileEnterable(const MobilityCostGrid & grid, TilePoint t)
    {
        return grid.tileEnterable(t.x, t.y);
    }

    namespace
    {
        void convertUniformStepsToTurns(std::span<std::int32_t> steps, std::int32_t stepsPerTurn)
        {
            for (auto & distance : steps)
            {
                if (distance == std::numeric_limits<std::int32_t>::max())
                    distance = UNIFIED_PROD_UNREACHABLE_TURNS;
                else if (distance > 0)
                    distance = 1 + (distance - 1) / stepsPerTurn;
            }
        }
    }

    // Exact turn-stepped Dijkstra matching pathfindingsystem.cpp:183 (unused MP cannot carry across turn boundaries).
    std::vector<std::int32_t> buildTurnSteppedTurns(const MobilityCostGrid & grid, TilePoint origin, std::int32_t mp)
    {
        const int w = grid.width();
        const int h = grid.height();
        const std::size_t n = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
        if (n == 0 || mp <= 0 || !grid.onGrid(origin.x, origin.y))
            return std::vector<std::int32_t>(n, UNIFIED_PROD_UNREACHABLE_TURNS);
        if (const auto uniformCost = grid.uniformStepCost(); uniformCost > 0)
        {
            if (mp >= uniformCost)
            {
                auto steps = computeUniformForwardSteps(grid, origin);
                convertUniformStepsToTurns(steps, mp / uniformCost);
                return steps;
            }
            std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
            turnsOut[static_cast<std::size_t>(origin.y) * static_cast<std::size_t>(w) +
                     static_cast<std::size_t>(origin.x)] = 0;
            return turnsOut;
        }
        if (grid.maxEdgeCost() <= 1)
        {
            std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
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
        if (n == 0 || mp <= 0 || targets.empty())
            return std::vector<std::int32_t>(n, UNIFIED_PROD_UNREACHABLE_TURNS);
        if (const auto uniformCost = grid.uniformStepCost(); uniformCost > 0)
        {
            if (mp >= uniformCost)
            {
                auto steps = computeUniformReverseSteps(grid, targets, minRange, maxRange);
                convertUniformStepsToTurns(steps, mp / uniformCost);
                return steps;
            }
            std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
            seedReverseMobilityTargets(grid, targets, minRange, maxRange, turnsOut);
            return turnsOut;
        }
        if (grid.maxEdgeCost() <= 1)
        {
            std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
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
        const auto seeds = seedReverseMobilityTargets(grid, targets, minRange, maxRange, bestState);

        if (mp <= MAX_DIAL_MP)
        {
            DialBucketQueue dial(mp);
            auto pushDial = [&](std::int32_t st, std::int32_t idx) { dial.push(st, idx); };
            for (const auto index : seeds)
                pushDial(0, index);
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
            for (const auto index : seeds)
                pushHeap(0, index);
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

    namespace
    {
        std::vector<std::int32_t> paidFerryTurnsWithOccupancy(
            const MobilityCostGrid & grid, std::int32_t start, std::int32_t mp, std::int32_t horizon,
            std::span<const FerryOccupant> occupancy, bool ignoreCollision, const ProductionFerryWork * work)
        {
            const int width = grid.width();
            const auto count = static_cast<std::size_t>(width) * grid.height();
            if (work != nullptr && !work->charge(3 * static_cast<std::int64_t>(count)))
                return {};
            std::vector<std::int32_t> turns(count, UNIFIED_PROD_UNREACHABLE_TURNS);
            std::vector<std::int32_t> spent(count);
            std::vector<std::int32_t> activationStamp(count);
            std::vector<std::int32_t> frontier{start};
            std::vector<std::int32_t> nextFrontier;
            turns[start] = 0;
            const auto occupantAt = [&](std::size_t cell) {
                return cell < occupancy.size() ? occupancy[cell] : FerryOccupant::Empty;
            };
            // Fresh movement points are available only at a vacant endpoint. Each
            // newly reached endpoint is a source for one bounded, multi-source activation.
            using Entry = std::pair<std::int32_t, std::int32_t>;
            for (std::int32_t turn = 1; turn < horizon && !frontier.empty(); ++turn)
            {
                std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> pending;
                for (const auto cell : frontier)
                {
                    if (work != nullptr && !work->charge())
                        return {};
                    activationStamp[cell] = turn;
                    spent[cell] = 0;
                    pending.emplace(0, cell);
                }
                nextFrontier.clear();
                while (!pending.empty())
                {
                    const auto [cost, cell] = pending.top();
                    pending.pop();
                    const bool settled = cost == spent[cell];
                    if (work != nullptr && !work->charge(settled ? ENTRY_DIRECTION_COUNT : 1))
                        return {};
                    if (!settled)
                        continue;
                    if (turns[cell] == UNIFIED_PROD_UNREACHABLE_TURNS && occupantAt(cell) == FerryOccupant::Empty)
                    {
                        turns[cell] = turn;
                        nextFrontier.push_back(cell);
                    }
                    for (const EntryDirection direction : ENTRY_DIRECTIONS)
                    {
                        const auto step = entryStep(direction);
                        const int x = cell % width + step.dx;
                        const int y = cell / width + step.dy;
                        if (!grid.onGrid(x, y))
                            continue;
                        const auto next = y * width + x;
                        const auto occupant = occupantAt(next);
                        if (!ignoreCollision && (occupant == FerryOccupant::Hostile || occupant == FerryOccupant::UnknownSide))
                            continue;
                        const auto edge = grid.uncheckedCost(next, direction);
                        if (edge < 0 || edge > mp - cost)
                            continue;
                        const auto total = cost + edge;
                        if (activationStamp[next] == turn && spent[next] <= total)
                            continue;
                        activationStamp[next] = turn;
                        spent[next] = total;
                        pending.emplace(total, next);
                    }
                }
                frontier.swap(nextFrontier);
            }
            return turns;
        }
    }

    std::vector<PaidFerryDockLabel> buildOptimisticPaidFerryDockField(
        const MobilityCostGrid & grid, std::span<const std::pair<TilePoint, std::int32_t>> embarks,
        std::int32_t movePoints, std::int32_t horizon)
    {
        const auto width = grid.width();
        const auto count = static_cast<std::size_t>(width) * grid.height();
        std::vector<PaidFerryDockLabel> result(count);
        if (movePoints <= 0 || horizon <= 1 || embarks.empty())
            return result;
        // Priority is the end-of-move state measured in turn-aligned bins. A
        // seed at the start of day t has the same boundary as a completed day t-1.
        const auto cutoff = std::min<std::int64_t>(
            std::numeric_limits<std::int32_t>::max() - movePoints,
            static_cast<std::int64_t>(horizon - 1) * movePoints);
        std::vector<std::int32_t> best(count, std::numeric_limits<std::int32_t>::max());
        using Entry = std::pair<std::int32_t, std::int32_t>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> pending;
        for (const auto & [tile, firstSail] : embarks)
        {
            const auto state = static_cast<std::int64_t>(std::max(0, firstSail - 1)) * movePoints;
            if (state > cutoff || !grid.onGrid(tile.x, tile.y))
                continue;
            const auto cell = tile.y * width + tile.x;
            if (state >= best[cell])
                continue;
            best[cell] = static_cast<std::int32_t>(state);
            result[cell].embark = tile;
            pending.emplace(best[cell], cell);
        }
        while (!pending.empty())
        {
            const auto [state, cell] = pending.top();
            pending.pop();
            if (state != best[cell])
                continue;
            result[cell].unloadLowerBound = state == 0 ? 1 : 1 + (state - 1) / movePoints;
            const auto push = [&](std::int32_t nextState, std::int32_t nextCell) {
                if (nextState <= cutoff)
                {
                    result[nextCell].embark = result[cell].embark;
                    pending.emplace(nextState, nextCell);
                }
            };
            relaxForwardTurnNeighbors(grid, width, grid.height(), movePoints, state, cell, best, push);
        }
        return result;
    }

    std::int32_t UnifiedProductionModel::exactPaidFerryMoveTurns(
        const ProductionUnitTemplate & unit, TilePoint origin, std::size_t destCell, const ProductionFerryWork * work) const
    {
        if (!m_fast || unit.movementPoints <= 0 || unit.gridId < 0 ||
            static_cast<std::size_t>(unit.gridId) >= m_input.grids.size())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto & grid = m_input.grids[unit.gridId];
        if (!grid.onGrid(origin.x, origin.y))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto n = static_cast<std::size_t>(grid.width()) * grid.height();
        if (destCell >= n)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto start = origin.y * grid.width() + origin.x;
        if (static_cast<std::size_t>(start) == destCell)
            return 0;
        const auto mp = unit.movementPoints;
        const bool useCollision = !unit.ignoresCollision && !m_input.immobileFerryOccupancy.empty();
        const auto key = std::tuple{unit.gridId, origin.x, origin.y, mp, useCollision};
        auto & fields = m_fast->paidFerryTurnFields;
        if (work != nullptr && !work->charge())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        auto field = fields.find(key);
        if (field == fields.end())
        {
            if (!m_input.immobileFerryOccupancy.empty())
            {
                auto turns = paidFerryTurnsWithOccupancy(grid, start, mp, m_input.horizonTurns,
                    m_input.immobileFerryOccupancy, unit.ignoresCollision, work);
                if (turns.empty())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return fields.emplace(key, std::move(turns)).first->second[destCell];
            }
            if (work != nullptr && !work->charge(2 * static_cast<std::int64_t>(n)))
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            constexpr auto unreachable = std::numeric_limits<std::int32_t>::max();
            std::vector<std::int32_t> best(n, unreachable);
            best[start] = 0;
            const auto latestStep = static_cast<std::int64_t>(m_input.horizonTurns - 1) * mp;
            using Cell = std::pair<std::int32_t, std::int32_t>;
            std::priority_queue<Cell, std::vector<Cell>, std::greater<Cell>> pending;
            pending.emplace(0, start);
            const auto push = [&](std::int32_t step, std::int32_t cell) {
                if (step <= latestStep)
                    pending.emplace(step, cell);
            };
            while (!pending.empty())
            {
                const auto [step, cell] = pending.top();
                pending.pop();
                const auto charge = step == best[cell] ? ENTRY_DIRECTION_COUNT : 1;
                if (work != nullptr && !work->charge(charge))
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                relaxForwardTurnNeighbors(grid, grid.width(), grid.height(), mp, step, cell, best, push);
            }
            for (auto & step : best)
            {
                if (step == unreachable || step > latestStep)
                    step = UNIFIED_PROD_UNREACHABLE_TURNS;
                else
                    step = step == 0 ? 1 : 1 + (step - 1) / mp;
            }
            best[start] = 0;
            field = fields.emplace(key, std::move(best)).first;
        }
        return field->second[destCell];
    }

    std::size_t ProdInternal::hashFerryBoardings(std::span<const ProductionFerryBoarding> boardings) noexcept
    {
        std::size_t hash = boardings.size();
        for (const auto & ride : boardings)
        {
            prodHashCombine(hash, static_cast<std::size_t>(ride.hull));
            for (const TilePoint p : {ride.embark, ride.dock, ride.landing, ride.vacateStop, ride.unloadOpening})
            {
                prodHashCombine(hash, static_cast<std::size_t>(p.x));
                prodHashCombine(hash, static_cast<std::size_t>(p.y));
            }
            prodHashCombine(hash, static_cast<std::size_t>(ride.boardTurn));
            prodHashCombine(hash, static_cast<std::size_t>(ride.unloadTurn));
            prodHashCombine(hash, static_cast<std::size_t>(ride.landingReleaseTurn));
            prodHashCombine(hash, ride.firstProperty);
            prodHashCombine(hash, static_cast<std::size_t>(ride.arrivalTurn));
            prodHashCombine(hash, ride.captures.size());
            for (const auto & capture : ride.captures)
            {
                prodHashCombine(hash, capture.property);
                prodHashCombine(hash, static_cast<std::size_t>(capture.arrivalTurn));
                prodHashCombine(hash, static_cast<std::size_t>(capture.completionTurn));
                prodHashCombine(hash, static_cast<std::size_t>(capture.releaseTurn));
                prodHashCombine(hash, capture.approach.size());
                for (const auto & stop : capture.approach)
                {
                    prodHashCombine(hash, static_cast<std::size_t>(stop.tile.x));
                    prodHashCombine(hash, static_cast<std::size_t>(stop.tile.y));
                    prodHashCombine(hash, static_cast<std::size_t>(stop.turn));
                }
            }
        }
        return hash;
    }

    namespace
    {
        struct FerryHullStop
        {
            std::int32_t turn;
            bool afterMovement;
            TilePoint tile;
        };

        bool ferryStopOrder(const FerryHullStop & a, const FerryHullStop & b)
        {
            return std::tie(a.turn, a.afterMovement) < std::tie(b.turn, b.afterMovement);
        }

        std::int32_t actionFuel(const ProductionUnitTemplate & hull, std::int32_t pathCost)
        {
            return static_cast<std::size_t>(pathCost) < hull.moveFuelByPathCost.size()
                ? hull.moveFuelByPathCost[pathCost] : pathCost;
        }

        // Keep the highest opening fuel for every (cell, MP spent) inside an
        // activation. Do not discard a slower route with more available fuel.
        enum class FerryFuelAction { WaitOrMove, ActAtDestination, Load };

        struct FerryMoveOrder
        {
            struct Interval
            {
                std::size_t tile;
                std::size_t enter;
                std::size_t leave;
                bool leavesTile;
                std::vector<std::size_t> incoming;
            };
            std::vector<Interval> tiles;
            bool isForest{true};

            auto find(std::size_t tile) const
            {
                const auto it = std::ranges::lower_bound(tiles, tile, {}, &Interval::tile);
                return it != tiles.end() && it->tile == tile ? it : tiles.end();
            }

            bool hasDeparture(std::size_t tile) const
            {
                const auto entry = find(tile);
                return entry != tiles.end() && entry->leavesTile;
            }

            bool restrictsOrigin(std::size_t tile) const
            {
                const auto entry = find(tile);
                return entry != tiles.end() && !entry->incoming.empty();
            }

            bool closesCycle(std::size_t from, std::size_t to, const ProductionFerryWork * work) const
            {
                if (from == to || tiles.empty())
                    return false;
                const auto origin = find(from);
                const auto destination = find(to);
                if (origin == tiles.end() || destination == tiles.end())
                    return false;
                if (isForest)
                {
                    const bool hit = origin->enter <= destination->enter && destination->enter < origin->leave;
                    if (hit && work != nullptr)
                        work->noteCollision();
                    return hit;
                }

                // An unload writes both the dock and the landing. Follow all
                // predecessors when the dated action graph is not a forest.
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(tiles.size())))
                    return true;
                const auto goal = static_cast<std::size_t>(destination - tiles.begin());
                std::vector<std::uint8_t> reached(tiles.size(), 0);
                std::vector<std::size_t> pending{static_cast<std::size_t>(origin - tiles.begin())};
                while (!pending.empty())
                {
                    const auto cell = pending.back();
                    pending.pop_back();
                    if (cell == goal)
                    {
                        if (work != nullptr)
                            work->noteCollision();
                        return true;
                    }
                    if (reached[cell])
                        continue;
                    reached[cell] = 1;
                    const auto & incoming = tiles[cell].incoming;
                    if (work != nullptr && !work->charge(1 + static_cast<std::int64_t>(incoming.size())))
                        return true;
                    pending.insert(pending.end(), incoming.begin(), incoming.end());
                }
                return false;
            }
        };
        using DatedFerryExchanges = std::vector<FerryMoveOrder>;

        struct FerryActivationLabel
        {
            std::int32_t cell;
            std::int32_t spent;
            std::int32_t openingClass;
            bool operator==(const FerryActivationLabel &) const = default;
        };
        struct FerryActivationLabelHash
        {
            std::size_t operator()(const FerryActivationLabel & label) const noexcept
            {
                auto hash = static_cast<std::size_t>(label.cell);
                prodHashCombine(hash, static_cast<std::size_t>(label.spent));
                prodHashCombine(hash, static_cast<std::size_t>(label.openingClass));
                return hash;
            }
        };

        struct FerryActivationTrace
        {
            std::span<std::int32_t> openingCell;
            std::int32_t * captureOpeningCell{nullptr};
        };

        struct FerryActivationEndpoint
        {
            std::size_t cell;
            std::int32_t fuel;
        };

        struct FerrySingleOpening
        {
            std::size_t cell;
            std::int32_t fuel;
            std::unordered_map<std::size_t, std::int32_t> & endpoints;
        };

        bool advanceFerryFuelActivation(const MobilityCostGrid & grid, std::span<const FerryOccupant> occupied,
                                        const ProductionUnitTemplate & hull, std::span<const std::int32_t> start,
                                        std::span<std::int32_t> end, FerryFuelAction action, std::size_t target,
                                        const ProductionFerryWork * work, std::int32_t * targetActionFuel, bool trackFuel,
                                        FerryActivationTrace trace = {}, const FerryMoveOrder & exchanges = {},
                                        const FerrySingleOpening * single = nullptr)
        {
            const auto width = grid.width();
            const auto occupantAt = [&](std::size_t cell) {
                return cell < occupied.size() ? occupied[cell] : FerryOccupant::Empty;
            };
            struct Move
            {
                std::int32_t cell;
                std::int32_t spent;
                std::int32_t fuel;
                std::int32_t allowance;
                std::int32_t openingCell;
                std::int32_t openingClass;
            };
            std::deque<Move> pending;
            std::map<std::int32_t, std::int32_t> mpByFuel;
            std::unordered_map<FerryActivationLabel, std::int32_t, FerryActivationLabelHash> best;
            const bool sparse = single != nullptr || trackFuel || !exchanges.tiles.empty();
            const auto keyOf = [&](std::int32_t cell, std::int32_t mp, std::int32_t openingClass) {
                return FerryActivationLabel{cell, trackFuel ? mp : 0, openingClass};
            };
            if (single == nullptr && work != nullptr && !work->charge(2 * static_cast<std::int64_t>(start.size())))
                return false;
            std::vector<std::int32_t> leastMp;
            if (!sparse)
            {
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(start.size())))
                    return false;
                leastMp.assign(start.size(), std::numeric_limits<std::int32_t>::max());
            }
            const auto recordEnd = [&](std::size_t cell, std::int32_t fuel, std::int32_t opening) {
                if (single != nullptr)
                {
                    if (action != FerryFuelAction::ActAtDestination || cell == target)
                    {
                        auto [entry, inserted] = single->endpoints.try_emplace(cell, fuel);
                        if (!inserted)
                            entry->second = std::max(entry->second, fuel);
                    }
                    return;
                }
                if (fuel > end[cell])
                {
                    end[cell] = fuel;
                    if (!trace.openingCell.empty())
                        trace.openingCell[cell] = opening;
                }
            };
            const auto recordCapture = [&](std::size_t cell, std::int32_t fuel, std::int32_t opening) {
                if (targetActionFuel != nullptr && cell == target && fuel > *targetActionFuel)
                {
                    *targetActionFuel = fuel;
                    if (trace.captureOpeningCell != nullptr)
                        *trace.captureOpeningCell = opening;
                }
            };
            const auto seedOpening = [&](std::size_t cell, std::int32_t fuel) {
                if (fuel < 0 || occupantAt(cell) != FerryOccupant::Empty || (action == FerryFuelAction::Load && cell == target))
                    return true;
                const auto opening = static_cast<std::int32_t>(cell);
                const auto stationaryFuel = trackFuel ? std::max(0, fuel - actionFuel(hull, 0)) : fuel;
                if (action != FerryFuelAction::Load)
                    recordEnd(cell, action == FerryFuelAction::ActAtDestination ? stationaryFuel : fuel, opening);
                recordCapture(cell, stationaryFuel, opening);
                auto [mp, inserted] = mpByFuel.try_emplace(fuel, hull.movementPoints);
                if (inserted && trackFuel)
                {
                    while (mp->second > 0 && actionFuel(hull, mp->second) > fuel)
                    {
                        if (work != nullptr && !work->charge())
                            return false;
                        --mp->second;
                    }
                }
                if (mp->second == 0)
                    return true;
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(std::bit_width(exchanges.tiles.size()))))
                    return false;
                const auto openingClass = exchanges.restrictsOrigin(cell) ? opening : -1;
                if (sparse)
                    best.emplace(keyOf(opening, 0, openingClass), trackFuel ? fuel : mp->second);
                else
                    leastMp[cell] = 0;
                pending.push_back({opening, 0, fuel, mp->second, opening, openingClass});
                return true;
            };
            if (single != nullptr)
            {
                if (!seedOpening(single->cell, single->fuel))
                    return false;
            }
            else
            {
                std::ranges::fill(end, -1);
                for (std::size_t cell = 0; cell < start.size(); ++cell)
                {
                    if (!seedOpening(cell, start[cell]))
                        return false;
                }
            }
            while (!pending.empty())
            {
                const auto step = pending.front();
                pending.pop_front();
                const bool current = sparse ? best.at(keyOf(step.cell, step.spent, step.openingClass)) ==
                    (trackFuel ? step.fuel : step.allowance - step.spent) : leastMp[step.cell] == step.spent;
                if (work != nullptr && !work->charge(current ? ENTRY_DIRECTION_COUNT : 1))
                    return false;
                if (!current)
                    continue;
                if (occupantAt(step.cell) == FerryOccupant::Empty)
                {
                    if (step.openingClass >= 0 && work != nullptr &&
                        !work->charge(2 * static_cast<std::int64_t>(std::bit_width(exchanges.tiles.size()))))
                        return false;
                    const auto destination = static_cast<std::size_t>(step.cell);
                    if (action == FerryFuelAction::Load && destination == target)
                        recordEnd(destination, step.fuel, step.openingCell);
                    else if (action != FerryFuelAction::Load &&
                             (step.openingClass < 0 || !exchanges.closesCycle(static_cast<std::size_t>(step.openingCell), destination, work)))
                    {
                        const auto charge = trackFuel ? actionFuel(hull, step.spent) : 0;
                        const auto remaining = std::max(0, step.fuel - charge);
                        recordEnd(destination, remaining, step.openingCell);
                        recordCapture(destination, remaining, step.openingCell);
                    }
                }
                for (const auto direction : ENTRY_DIRECTIONS)
                {
                    const auto offset = entryStep(direction);
                    const int x = step.cell % width + offset.dx;
                    const int y = step.cell / width + offset.dy;
                    if (!grid.onGrid(x, y))
                        continue;
                    const auto cell = y * width + x;
                    const auto occupant = occupantAt(cell);
                    if (!hull.ignoresCollision && (occupant == FerryOccupant::Hostile || occupant == FerryOccupant::UnknownSide))
                        continue;
                    const auto edge = grid.uncheckedCost(cell, direction);
                    if (edge < 0 || edge > step.allowance - step.spent)
                        continue;
                    const auto spent = step.spent + edge;
                    if (sparse)
                    {
                        const auto score = trackFuel ? step.fuel : step.allowance - spent;
                        auto [label, inserted] = best.try_emplace(keyOf(cell, spent, step.openingClass), score);
                        if (!inserted && label->second >= score)
                            continue;
                        label->second = score;
                    }
                    else
                    {
                        if (spent >= leastMp[cell])
                            continue;
                        leastMp[cell] = spent;
                    }
                    pending.push_back({cell, spent, step.fuel, step.allowance, step.openingCell, step.openingClass});
                }
            }
            return true;
        }

        std::int32_t paidFerryFuelAtDawn(const ProductionUnitTemplate & unit, std::size_t cell,
                                         std::int32_t beforeDawn, bool justCaptured = false)
        {
            if (beforeDawn < 0 || unit.maxFuel <= 0)
                return beforeDawn;
            const auto afterBurn = static_cast<std::int64_t>(beforeDawn) - *unit.dailyFuelBurn;
            const auto share = cell < unit.dawnFuelServiceByCell.size() &&
                (justCaptured || unit.dawnFuelServiceByCell[cell].owner == OwnerSign::Ours)
                ? unit.dawnFuelServiceByCell[cell].tankShare : 0.0;
            // Native Unit::refill truncates the combined value, then clamps to the tank.
            const auto afterService = static_cast<std::int64_t>(static_cast<double>(afterBurn) + unit.maxFuel * share);
            return static_cast<std::int32_t>(std::clamp<std::int64_t>(afterService, -1, unit.maxFuel));
        }

        struct FerryPassengerOccupation
        {
            TilePoint tile;
            std::int32_t begin;
            std::int32_t end;
        };

        template <typename Visitor>
        bool visitFerryPassengerOccupations(const ProductionModelInput & input,
            std::span<const ProductionFerryBoarding> bookings, const ProductionFerryWork * work, const Visitor & visit)
        {
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(bookings.size())))
                return false;
            for (const auto & ride : bookings)
            {
                if (!visit(FerryPassengerOccupation{ride.landing, ride.unloadTurn, ride.landingReleaseTurn}))
                    return false;
                if (ride.vacateStop != INVALID_TILE &&
                    !visit(FerryPassengerOccupation{ride.vacateStop, ride.landingReleaseTurn - 1, input.horizonTurns}))
                    return false;
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(ride.captures.size())))
                    return false;
                for (std::size_t index = 0; index < ride.captures.size(); ++index)
                {
                    const auto & capture = ride.captures[index];
                    if (capture.property < input.properties.size() &&
                        !visit(FerryPassengerOccupation{input.properties[capture.property].tile, capture.arrivalTurn,
                                                       std::min(input.horizonTurns, capture.releaseTurn)}))
                        return false;
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(capture.approach.size())))
                        return false;
                    for (const auto & stop : capture.approach)
                    {
                        if (!visit(FerryPassengerOccupation{stop.tile, stop.turn, stop.turn + 1}))
                            return false;
                    }
                }
            }
            return true;
        }

        using FerryServiceDates = std::map<std::size_t, std::int32_t>;

        bool collectFerryServiceDates(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
            std::span<const ProductionFerryBoarding> bookings, const ProductionFerryWork * work,
            FerryServiceDates & serviceDates)
        {
            if (rider.maxFuel <= 0 || rider.dawnFuelServiceByCell.empty())
                return true;
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(bookings.size())))
                return false;
            for (const auto & ride : bookings)
            {
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(ride.captures.size())))
                    return false;
                for (const auto & capture : ride.captures)
                {
                    if (capture.property >= input.properties.size())
                        continue;
                    const auto & property = input.properties[capture.property];
                    if (property.singleTurnStepActivate || property.tile.x < 0 || property.tile.x >= input.width ||
                        property.tile.y < 0 || property.tile.y >= input.height)
                        continue;
                    const auto cell = static_cast<std::size_t>(property.tile.y) * input.width + property.tile.x;
                    if (cell >= rider.dawnFuelServiceByCell.size() || rider.dawnFuelServiceByCell[cell].tankShare <= 0.0)
                        continue;
                    auto [entry, inserted] = serviceDates.try_emplace(cell, capture.completionTurn);
                    if (!inserted)
                        entry->second = std::min(entry->second, capture.completionTurn);
                }
            }
            return true;
        }

        bool ferryServiceHasBeenCaptured(const FerryServiceDates & dates, std::size_t cell, std::int32_t dawn)
        {
            const auto entry = dates.find(cell);
            return entry != dates.end() && entry->second <= dawn;
        }

        bool collectFerryClosingOccupations(const ProductionModelInput & input,
            std::span<const ProductionFerryBoarding> bookings, const MobilityCostGrid & grid,
            std::int32_t firstTurn, std::int32_t lastTurn, const ProductionFerryWork * work,
            std::vector<FerryPassengerOccupation> & occupied, std::optional<std::ptrdiff_t> movingHull = std::nullopt)
        {
            if (work != nullptr && work->relaxPassengerCollisions)
                return true;
            if (!visitFerryPassengerOccupations(input, bookings, work, [&](const FerryPassengerOccupation & interval) {
                    if (interval.end > firstTurn && interval.begin <= lastTurn && grid.onGrid(interval.tile.x, interval.tile.y))
                        occupied.push_back(interval);
                    return true;
                }))
                return false;
            if (work != nullptr && !work->charge((movingHull ? 3 : 1) * static_cast<std::int64_t>(bookings.size())))
                return false;
            const auto reserveClose = [&](TilePoint tile, std::int32_t day) {
                if (day >= firstTurn && day <= lastTurn && grid.onGrid(tile.x, tile.y))
                    occupied.push_back({tile, day, day + 1});
            };
            for (const auto & ride : bookings)
            {
                if (movingHull && ride.hull == *movingHull)
                    continue;
                reserveClose(ride.dock, ride.unloadTurn);
                if (movingHull)
                {
                    // A witnessed dawn opening of another hull also occupies
                    // the tile at the preceding close, after purchases.
                    if (ride.boardTurn > firstTurn)
                        reserveClose(ride.embark, ride.boardTurn - 1);
                    if (ride.unloadTurn > firstTurn)
                        reserveClose(ride.unloadOpening, ride.unloadTurn - 1);
                }
            }
            return true;
        }

        bool collectDatedFerryExchanges(const ProductionModelInput & input, const MobilityCostGrid & grid,
            std::span<const ProductionFerryBoarding> bookings, std::int32_t first, std::int32_t last,
            const ProductionFerryWork * work, DatedFerryExchanges & exchanges)
        {
            if (bookings.empty() || first > last || (work != nullptr && work->relaxPassengerCollisions))
                return true;
            const auto count = static_cast<std::size_t>(last - first + 1);
            const auto stopLookupCost = 1 + static_cast<std::int64_t>(std::bit_width(bookings.size()));
            if (work != nullptr && !work->charge(2 * static_cast<std::int64_t>(count) +
                    3 * static_cast<std::int64_t>(bookings.size()) * stopLookupCost))
                return false;
            exchanges.resize(count);
            struct Action
            {
                std::optional<std::size_t> moveDestination;
                std::vector<std::size_t> unloadDestinations;
            };
            std::vector<std::map<std::size_t, Action>> moves(count);
            const auto cellOf = [&](TilePoint tile) { return static_cast<std::size_t>(tile.y) * grid.width() + tile.x; };
            const auto addMove = [&](TilePoint from, TilePoint to, std::int32_t turn) {
                if (turn < first || turn > last || from == to || !grid.onGrid(from.x, from.y) || !grid.onGrid(to.x, to.y))
                    return true;
                if (work != nullptr && !work->charge())
                    return false;
                const auto destination = cellOf(to);
                auto & destinationSlot = moves[turn - first][cellOf(from)].moveDestination;
                if (destinationSlot && *destinationSlot != destination)
                    return false;
                destinationSlot = destination;
                return true;
            };
            std::map<std::pair<std::ptrdiff_t, std::int32_t>, TilePoint> hullDawn;
            std::map<std::pair<std::int32_t, std::size_t>, std::ptrdiff_t> dawnOccupant;
            const auto addDawn = [&](std::ptrdiff_t hull, std::int32_t day, TilePoint tile) {
                if (hull < 0 || day < first || day > last || !grid.onGrid(tile.x, tile.y))
                    return true;
                const auto [where, inserted] = hullDawn.try_emplace(std::pair{hull, day}, tile);
                if (!inserted && where->second != tile)
                    return false;
                const auto [occupant, vacant] = dawnOccupant.try_emplace(std::pair{day, cellOf(tile)}, hull);
                return vacant || occupant->second == hull;
            };
            for (const auto & ride : bookings)
            {
                if (!addDawn(ride.hull, ride.boardTurn, ride.embark) ||
                    !addDawn(ride.hull, ride.unloadTurn, ride.unloadOpening) ||
                    (ride.unloadTurn >= first - 1 && ride.unloadTurn < last &&
                     !addDawn(ride.hull, ride.unloadTurn + 1, ride.dock)))
                    return false;
            }
            for (const auto & ride : bookings)
            {
                if (ride.unloadTurn >= first && ride.unloadTurn <= last)
                {
                    auto opening = ride.boardTurn == ride.unloadTurn ? ride.embark : ride.unloadOpening;
                    if (opening == INVALID_TILE && ride.hull >= 0)
                    {
                        const auto dawn = hullDawn.find({ride.hull, ride.unloadTurn});
                        if (dawn != hullDawn.end())
                            opening = dawn->second;
                    }
                    // All riders being unloaded share one hull activation, including
                    // riders already aboard when another booking proves its dawn tile.
                    if (grid.onGrid(opening.x, opening.y))
                    {
                        if (!addMove(opening, ride.dock, ride.unloadTurn))
                            return false;
                        if (opening != ride.landing && grid.onGrid(ride.landing.x, ride.landing.y))
                            moves[ride.unloadTurn - first][cellOf(opening)].unloadDestinations.push_back(cellOf(ride.landing));
                    }
                }
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(ride.captures.size())))
                    return false;
                auto previous = ride.landing;
                const auto addPassengerMove = [&](TilePoint to, std::int32_t turn) {
                    const auto from = previous;
                    previous = to;
                    // On the unload activation the passenger's origin is
                    // created by the hull action, not occupied at dawn.
                    return turn <= ride.unloadTurn || addMove(from, to, turn);
                };
                for (const auto & capture : ride.captures)
                {
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(capture.approach.size())))
                        return false;
                    for (const auto & stop : capture.approach)
                    {
                        if (!addPassengerMove(stop.tile, stop.turn))
                            return false;
                    }
                    if (capture.property < input.properties.size() &&
                        !addPassengerMove(input.properties[capture.property].tile, capture.arrivalTurn))
                        return false;
                }
                if (ride.vacateStop != INVALID_TILE &&
                    !addPassengerMove(ride.vacateStop, ride.landingReleaseTurn - 1))
                    return false;
            }

            for (std::size_t day = 0; day < moves.size(); ++day)
            {
                auto & order = exchanges[day];
                const auto & planned = moves[day];
                const auto lookupCost = static_cast<std::int64_t>(std::bit_width(planned.size())) + 1;
                if (work != nullptr && !work->charge(3 * static_cast<std::int64_t>(planned.size()) * lookupCost))
                    return false;
                struct Vertex
                {
                    std::vector<std::size_t> parents;
                    std::size_t successors{0};
                    std::size_t index{0};
                    bool leavesTile{false};
                };
                std::map<std::size_t, Vertex> vertices;
                for (const auto & [from, action] : planned)
                {
                    auto & vertex = vertices[from];
                    auto destinations = action.unloadDestinations;
                    if (action.moveDestination)
                        destinations.push_back(*action.moveDestination);
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(destinations.size() *
                            (lookupCost + std::bit_width(destinations.size())))))
                        return false;
                    std::ranges::sort(destinations);
                    const auto unique = std::ranges::unique(destinations);
                    destinations.erase(unique.begin(), unique.end());
                    vertex.successors = destinations.size();
                    vertex.leavesTile = action.moveDestination.has_value();
                    order.isForest &= destinations.size() <= 1;
                    for (const auto destination : destinations)
                        vertices[destination].parents.push_back(from);
                }
                order.tiles.reserve(vertices.size());
                std::vector<std::size_t> successorCounts;
                std::vector<std::size_t> roots;
                for (auto & [tile, vertex] : vertices)
                {
                    vertex.index = order.tiles.size();
                    order.tiles.push_back({tile, 0, 0, vertex.leavesTile, {}});
                    successorCounts.push_back(vertex.successors);
                    if (vertex.successors == 0)
                        roots.push_back(vertex.index);
                }
                for (const auto & [tile, vertex] : vertices)
                {
                    auto & incoming = order.tiles[vertex.index].incoming;
                    incoming.reserve(vertex.parents.size());
                    for (const auto parent : vertex.parents)
                        incoming.push_back(vertices.at(parent).index);
                }
                if (order.isForest)
                {
                    // In a reverse forest, reachability is a subtree lookup.
                    struct WalkFrame { std::size_t index; std::size_t nextChild; };
                    std::vector<WalkFrame> walk;
                    std::size_t clock = 0;
                    for (const auto root : roots)
                    {
                        order.tiles[root].enter = clock++;
                        walk.push_back({root, 0});
                        while (!walk.empty())
                        {
                            auto & frame = walk.back();
                            auto & vertex = order.tiles[frame.index];
                            if (frame.nextChild == vertex.incoming.size())
                            {
                                vertex.leave = clock;
                                walk.pop_back();
                                continue;
                            }
                            const auto child = vertex.incoming[frame.nextChild++];
                            order.tiles[child].enter = clock++;
                            walk.push_back({child, 0});
                        }
                    }
                    if (clock != order.tiles.size())
                        return false;
                }
                else
                {
                    // Remove each sink once. Any remaining action is in or
                    // depends on a closed movement/unload cycle.
                    for (std::size_t i = 0; i < roots.size(); ++i)
                    {
                        for (const auto predecessor : order.tiles[roots[i]].incoming)
                        {
                            if (--successorCounts[predecessor] == 0)
                                roots.push_back(predecessor);
                        }
                    }
                    if (roots.size() != order.tiles.size())
                        return false;
                }
            }
            return true;
        }

        const FerryMoveOrder & ferryExchangesOn(const DatedFerryExchanges & exchanges, std::int32_t index)
        {
            static const FerryMoveOrder empty;
            return exchanges.empty() ? empty : exchanges[index];
        }

        struct FerryFuelJourney
        {
            FerryFuelAction finalAction{FerryFuelAction::ActAtDestination};
            std::optional<std::int32_t> clearSourceAfterTurn;
            std::span<std::int32_t> targetArrivals;
            std::span<const std::uint8_t> acquiredService;
            std::span<const ProductionFerryBoarding> bookings;
            std::optional<std::ptrdiff_t> movingHull;
            bool ignoreFuel{false};
            bool stopAtFirstArrival{false};
            PaidFerryArrivalPrefix * prefix{nullptr};
            PaidFerryArrivalWitnesses witnesses;
        };

        std::int32_t ferryFuelBetweenStops(const ProductionModelInput & input, const ProductionUnitTemplate & hull,
                                           const FerryHullStop & from, const FerryHullStop & to,
                                           std::int32_t atFrom, const ProductionFerryWork * work,
                                           const FerryFuelJourney & journey = {})
        {
            if (from.turn == to.turn && from.afterMovement == to.afterMovement)
                return from.tile == to.tile ? atFrom : -1;
            const auto & grid = input.grids[hull.gridId];
            const auto cells = static_cast<std::size_t>(grid.width()) * grid.height();
            if (work != nullptr && !work->charge(2 * static_cast<std::int64_t>(cells)))
                return -1;
            const auto cellOf = [&](TilePoint tile) { return static_cast<std::size_t>(tile.y) * grid.width() + tile.x; };
            const auto source = cellOf(from.tile);
            const auto target = cellOf(to.tile);
            std::vector<std::int32_t> fuel(cells, -1);
            std::vector<std::int32_t> after(cells);
            std::vector<FerryPassengerOccupation> occupied;
            if (!collectFerryClosingOccupations(input, journey.bookings, grid, from.turn, to.turn, work, occupied,
                    journey.movingHull))
                return -1;
            DatedFerryExchanges exchanges;
            if (!collectDatedFerryExchanges(input, grid, journey.bookings, from.turn, to.turn, work, exchanges))
                return -1;
            const bool trackFuel = hull.maxFuel > 0 && !journey.ignoreFuel;
            FerryServiceDates serviceDates;
            if (trackFuel && !collectFerryServiceDates(input, hull, journey.bookings, work, serviceDates))
                return -1;
            const auto atDawn = [&](std::size_t cell, std::int32_t available, std::int32_t dawn) {
                if (!trackFuel || available < 0)
                    return available;
                const bool acquired = (cell < journey.acquiredService.size() && journey.acquiredService[cell] != 0) ||
                    ferryServiceHasBeenCaptured(serviceDates, cell, dawn);
                return paidFerryFuelAtDawn(hull, cell, available, acquired);
            };
            const auto firstArrival = to.turn + 1 - static_cast<std::int32_t>(journey.targetArrivals.size());
            const auto openingTurn = from.turn + from.afterMovement;
            auto firstTurn = openingTurn;
            const bool traceRoutes = !journey.witnesses.routes.empty() && to.turn > openingTurn;
            std::vector<std::shared_ptr<const std::vector<std::int32_t>>> history;
            auto * prefix = journey.clearSourceAfterTurn ? journey.prefix : nullptr;
            if (prefix != nullptr && !prefix->openingFuel.empty() && prefix->turn >= firstTurn &&
                prefix->turn <= *journey.clearSourceAfterTurn && prefix->turn <= firstArrival && prefix->turn <= to.turn)
            {
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(cells + prefix->openingHistory.size())))
                    return -1;
                firstTurn = prefix->turn;
                std::ranges::copy(prefix->openingFuel, fuel.begin());
                history = prefix->openingHistory;
            }
            else
                fuel[source] = from.afterMovement ? atDawn(source, atFrom, firstTurn) : atFrom;
            for (auto turn = firstTurn; turn <= to.turn; ++turn)
            {
                if (turn == to.turn && !to.afterMovement)
                    return fuel[target];
                const bool isFinalMove = turn == to.turn;
                const auto action = isFinalMove ? journey.finalAction : FerryFuelAction::WaitOrMove;
                std::int32_t * arrivalFuel = !isFinalMove && turn >= firstArrival ? &journey.targetArrivals[turn - firstArrival] : nullptr;
                std::shared_ptr<std::vector<std::int32_t>> openings;
                std::int32_t captureOpening = -1;
                if (traceRoutes)
                {
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(cells)))
                        return -1;
                    openings = std::make_shared<std::vector<std::int32_t>>(cells, -1);
                }
                const FerryActivationTrace trace{openings ? std::span(*openings) : std::span<std::int32_t>{}, &captureOpening};
                if (!advanceFerryFuelActivation(grid, input.immobileFerryOccupancy, hull, fuel, after, action, target,
                                                work, arrivalFuel, trackFuel, trace, ferryExchangesOn(exchanges, turn - from.turn)))
                    return -1;
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(occupied.size())))
                    return -1;
                for (const auto & interval : occupied)
                {
                    if (turn < interval.begin || turn >= interval.end)
                        continue;
                    const auto cell = cellOf(interval.tile);
                    if (journey.movingHull && turn == interval.end - 1 && turn > interval.begin &&
                        ferryExchangesOn(exchanges, turn - from.turn).hasDeparture(cell))
                        continue;
                    if (after[cell] >= 0 || (arrivalFuel != nullptr && target == cell && *arrivalFuel >= 0))
                    {
                        if (work != nullptr)
                            work->noteCollision();
                    }
                    after[cell] = -1;
                    if (arrivalFuel != nullptr && target == cell)
                        *arrivalFuel = -1;
                }
                // Untraced queries promise a continuous vacancy. A traced
                // route can independently reserve a later return to the tile.
                const bool clearsSource = journey.clearSourceAfterTurn &&
                    (journey.witnesses.routes.empty() ? turn >= *journey.clearSourceAfterTurn :
                                                       turn == *journey.clearSourceAfterTurn);
                if (clearsSource)
                {
                    after[source] = -1;
                    if (arrivalFuel != nullptr && target == source)
                        *arrivalFuel = -1;
                }
                if (journey.witnesses.exactClearance && journey.clearSourceAfterTurn && turn < *journey.clearSourceAfterTurn)
                {
                    // The clearance date denotes the first departure, so all
                    // earlier end positions must still be on the source tile.
                    const auto waitingFuel = after[source];
                    if (waitingFuel < 0 || (work != nullptr && !work->charge(static_cast<std::int64_t>(cells))))
                        return -1;
                    std::ranges::fill(after, -1);
                    after[source] = waitingFuel;
                }
                if (const auto & required = journey.witnesses.required; required && !isFinalMove)
                {
                    const auto & stop = (*required)[turn - openingTurn];
                    if (stop.turn != turn || !grid.onGrid(stop.tile.x, stop.tile.y))
                        return -1;
                    const auto stopCell = cellOf(stop.tile);
                    const auto remaining = after[stopCell];
                    if (remaining < 0 || (work != nullptr && !work->charge(static_cast<std::int64_t>(cells))))
                        return -1;
                    std::ranges::fill(after, -1);
                    after[stopCell] = remaining;
                }
                if (traceRoutes && (isFinalMove ? after[target] >= 0 : arrivalFuel != nullptr && *arrivalFuel >= 0))
                {
                    auto & stops = journey.witnesses.routes[turn - firstArrival];
                    const auto days = static_cast<std::size_t>(turn - openingTurn);
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(days)))
                        return -1;
                    stops.resize(days);
                    auto cell = isFinalMove ? (*openings)[target] : captureOpening;
                    for (auto index = days; index > 0; --index)
                    {
                        Q_ASSERT(cell >= 0);
                        stops[index - 1] = {{cell % grid.width(), cell / grid.width()},
                            openingTurn + static_cast<std::int32_t>(index) - 1};
                        cell = (*history[index - 1])[cell];
                    }
                }
                if (traceRoutes && !isFinalMove)
                    history.push_back(std::move(openings));
                if (isFinalMove)
                {
                    if (!journey.targetArrivals.empty())
                        journey.targetArrivals.back() = after[target];
                    return after[target];
                }
                // Arrival dates for capture legs are the first activation ends
                // on that tile. Emit this day's arrival before removing the label.
                if (journey.stopAtFirstArrival && source != target)
                    after[target] = -1;
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(cells)))
                    return -1;
                for (std::size_t cell = 0; cell < cells; ++cell)
                    fuel[cell] = atDawn(cell, after[cell], turn + 1);
                if (prefix != nullptr && turn < *journey.clearSourceAfterTurn && turn + 1 > prefix->turn)
                {
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(cells + history.size())))
                        return -1;
                    prefix->openingFuel.assign(fuel.begin(), fuel.end());
                    prefix->openingHistory = history;
                    prefix->turn = turn + 1;
                }
            }
            return -1;
        }

        bool hasPaidFerryHullFuel(const UnifiedProductionModel & model, const ProductionUnitTemplate & hull,
                                  int hullTemplate, TilePoint origin, std::int32_t firstTurn,
                                  std::span<const FerryHullStop> priorStops, const ProductionFerryBoarding & ride,
                                  std::span<const ProductionFerryBoarding> committed, const ProductionFerryWork * work)
        {
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(committed.size())))
                return false;
            const bool needsDatedPath = ride.unloadOpening != INVALID_TILE ||
                std::ranges::any_of(committed, [&](const ProductionFerryBoarding & booking) {
                    return booking.hull == ride.hull && booking.unloadOpening != INVALID_TILE;
                });
            const bool trackFuel = hull.maxFuel > 0;
            if (!needsDatedPath && !trackFuel)
                return true;
            if (trackFuel && !hull.dailyFuelBurn)
                return false;
            using Access = UnifiedProductionInternalAccess;
            const auto & input = Access::input(model);
            if (hull.gridId < 0 || static_cast<std::size_t>(hull.gridId) >= input.grids.size())
                return false;
            const auto & grid = input.grids[hull.gridId];
            const auto burn = hull.dailyFuelBurn.value_or(0);
            const auto lastTurn = priorStops.empty() ? ride.unloadTurn : std::max(ride.unloadTurn, priorStops.back().turn);
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(hull.moveFuelByPathCost.size())))
                return false;
            auto maxActionFuel = hull.moveFuelByPathCost.size() > static_cast<std::size_t>(hull.movementPoints)
                ? 0 : hull.movementPoints;
            for (const auto cost : hull.moveFuelByPathCost)
                maxActionFuel = std::max(maxActionFuel, cost);
            // Every physically legal itinerary fits in this fuel envelope.
            if (!needsDatedPath && static_cast<std::int64_t>(burn) * lastTurn +
                static_cast<std::int64_t>(maxActionFuel) * (lastTurn - firstTurn + 1) <= hull.maxFuel)
                return true;

            const auto stopCount = priorStops.size() + 2 + (ride.unloadOpening != INVALID_TILE);
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(stopCount) *
                    (1 + static_cast<std::int64_t>(std::bit_width(stopCount)))))
                return false;
            std::vector<FerryHullStop> stops(priorStops.begin(), priorStops.end());
            stops.reserve(stopCount);
            stops.push_back({ride.boardTurn, false, ride.embark});
            if (ride.unloadOpening != INVALID_TILE)
                stops.push_back({ride.unloadTurn, false, ride.unloadOpening});
            stops.push_back({ride.unloadTurn, true, ride.dock});
            std::ranges::sort(stops, ferryStopOrder);
            const auto cell = static_cast<std::size_t>(origin.y) * grid.width() + origin.x;
            // Shortest-turn path across static stops plus idle stationary waiting certifies hull fuel in O(|stops|).
            if (!needsDatedPath && trackFuel && burn >= 0 && actionFuel(hull, 0) == 0)
            {
                const auto stopVacant = [&](TilePoint tile) {
                    if (!grid.onGrid(tile.x, tile.y))
                        return false;
                    const auto c = static_cast<std::size_t>(tile.y) * grid.width() + tile.x;
                    return c >= input.immobileFerryOccupancy.size() ||
                        input.immobileFerryOccupancy[c] == FerryOccupant::Empty;
                };
                bool allVacant = stopVacant(origin);
                std::int64_t minMoveTurns = 0;
                FerryHullStop envPrev{firstTurn, false, origin};
                for (const auto & next : stops)
                {
                    if (!stopVacant(next.tile))
                        allVacant = false;
                    if (next.turn == envPrev.turn && next.afterMovement == envPrev.afterMovement && next.tile == envPrev.tile)
                        continue;
                    if (next.tile != envPrev.tile)
                    {
                        const auto nextCell = static_cast<std::size_t>(next.tile.y) * grid.width() + next.tile.x;
                        const auto mv = Access::exactPaidFerryMoveTurns(model, hull, envPrev.tile, nextCell, work);
                        if (work != nullptr && work->exhausted)
                            return false;
                        const auto avail = (next.turn + next.afterMovement) - (envPrev.turn + envPrev.afterMovement);
                        if (mv >= UNIFIED_PROD_UNREACHABLE_TURNS || mv > avail)
                            return false;
                        minMoveTurns += mv;
                    }
                    envPrev = next;
                }
                if (allVacant && static_cast<std::int64_t>(burn) * lastTurn +
                    minMoveTurns * static_cast<std::int64_t>(maxActionFuel) <= hull.maxFuel)
                {
                    return true;
                }
            }
            auto fuel = trackFuel ? hull.maxFuel : 0;
            if (trackFuel)
            {
                for (std::int32_t dawn = 1; dawn <= firstTurn && fuel >= 0; ++dawn)
                    fuel = paidFerryFuelAtDawn(hull, cell, fuel);
            }
            if (fuel < 0)
                return false;
            // At an exact stop the maximum remaining fuel dominates all smaller
            // amounts at that tile and activation phase. Reuse complete prefixes.
            FerryHullStop previous{firstTurn, false, origin};
            using FuelKey = std::pair<int, Access::FastCache::PaidFerryFuelPrefix>;
            FuelKey key{hullTemplate, {}};
            auto * fast = const_cast<Access::FastCache *>(Access::fastPtr(model));
            // This memo only describes static routes. Dated vacancy and
            // acquired service depend on the committed passenger journal.
            auto * cache = !needsDatedPath && fast != nullptr && hullTemplate >= 0 ? &fast->paidFerryFuelByPrefix : nullptr;
            if (cache != nullptr)
                key.second.emplace_back(firstTurn, false, origin.x, origin.y);
            FerryFuelJourney journey;
            if (needsDatedPath)
            {
                journey.bookings = committed;
                journey.movingHull = ride.hull;
                journey.ignoreFuel = !trackFuel;
            }
            for (const auto & next : stops)
            {
                if (next.turn == previous.turn && next.afterMovement == previous.afterMovement && next.tile == previous.tile)
                    continue;
                if (cache != nullptr)
                {
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(key.second.size())))
                        return false;
                    key.second.emplace_back(next.turn, next.afterMovement, next.tile.x, next.tile.y);
                    if (const auto memo = cache->find(key); memo != cache->end())
                    {
                        fuel = memo->second;
                        if (fuel < 0)
                            return false;
                        previous = next;
                        continue;
                    }
                }
                fuel = ferryFuelBetweenStops(input, hull, previous, next, fuel, work, journey);
                if (work != nullptr && work->exhausted)
                    return false;
                if (cache != nullptr)
                    cache->emplace(key, fuel);
                if (fuel < 0)
                    return false;
                previous = next;
            }
            return true;
        }
    }

    bool paidFerryPassengerFuelIsAmple(const ProductionUnitTemplate & rider, std::int32_t horizon)
    {
        if (rider.maxFuel <= 0)
            return true;
        if (!rider.dailyFuelBurn || !rider.loadedDawnFuelBurn)
            return false;
        auto maximumMove = rider.moveFuelByPathCost.size() > static_cast<std::size_t>(rider.movementPoints)
            ? 0 : rider.movementPoints;
        for (const auto charge : rider.moveFuelByPathCost)
            maximumMove = std::max(maximumMove, charge);
        const auto burn = std::max(*rider.dailyFuelBurn, *rider.loadedDawnFuelBurn);
        return (static_cast<std::int64_t>(maximumMove) + burn) * std::max(0, horizon - 1) <= rider.maxFuel;
    }

    std::int32_t paidFerryPassengerFuelAtUnload(const UnifiedProductionModel & model, int riderTemplate,
        const ProductionUnitTemplate & rider, const ProductionUnitTemplate & hull, TilePoint origin,
        std::int32_t firstTurn, const ProductionFerryBoarding & ride, const ProductionFerryWork * work)
    {
        if (rider.maxFuel > 0 && (!rider.dailyFuelBurn || (ride.boardTurn < ride.unloadTurn && !rider.loadedDawnFuelBurn)))
            return -1;
        using Access = UnifiedProductionInternalAccess;
        const auto & input = Access::input(model);
        if (rider.gridId < 0 || static_cast<std::size_t>(rider.gridId) >= input.grids.size())
            return -1;
        const auto & grid = input.grids[static_cast<std::size_t>(rider.gridId)];
        const auto cellAt = [&](TilePoint tile) { return static_cast<std::size_t>(tile.y) * grid.width() + tile.x; };
        const auto originCell = cellAt(origin);
        const auto embarkCell = cellAt(ride.embark);
        const auto launchFuel = paidFerryFuelAtDawn(rider, originCell, rider.maxFuel);
        if (launchFuel < 0 || ride.boardTurn < firstTurn)
            return -1;
        std::int32_t fuel = -1;
        auto * fast = const_cast<Access::FastCache *>(Access::fastPtr(model));
        if (fast != nullptr && riderTemplate >= 0)
        {
            constexpr int PASSENGER_LOAD_TURN_SHIFT = 32;
            const auto turnIdx = static_cast<std::size_t>(ride.boardTurn - firstTurn);
            const std::uint64_t loadKey =
                (static_cast<std::uint64_t>(turnIdx) << PASSENGER_LOAD_TURN_SHIFT) |
                static_cast<std::uint64_t>(embarkCell);
            auto & entry = fast->paidFerryPassengerLoadCache[
                Access::FastCache::PaidFerryPassengerLoadKey{riderTemplate, rider.movementPoints, originCell, firstTurn}];
            if (const auto hit = entry.loadFuelByTurnCell.find(loadKey); hit != entry.loadFuelByTurnCell.end())
            {
                if (work != nullptr && !work->charge())
                    return -1;
                fuel = hit->second;
            }
            else
            {
                const auto cells = static_cast<std::size_t>(grid.width()) * grid.height();
                const bool trackFuel = rider.maxFuel > 0;
                if (entry.openingFuelByTurn.empty())
                {
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(cells)))
                        return -1;
                    std::vector<std::int32_t> init(cells, -1);
                    init[originCell] = launchFuel;
                    entry.openingFuelByTurn.push_back(std::move(init));
                }
                while (entry.openingFuelByTurn.size() <= turnIdx)
                {
                    std::vector<std::int32_t> nextAfter(cells, -1);
                    if (!advanceFerryFuelActivation(grid, input.immobileFerryOccupancy, rider,
                            entry.openingFuelByTurn.back(), nextAfter, FerryFuelAction::WaitOrMove,
                            0, work, nullptr, trackFuel))
                        return -1;
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(cells)))
                        return -1;
                    if (trackFuel)
                    {
                        for (std::size_t c = 0; c < cells; ++c)
                        {
                            if (nextAfter[c] >= 0)
                                nextAfter[c] = paidFerryFuelAtDawn(rider, c, nextAfter[c], false);
                        }
                    }
                    entry.openingFuelByTurn.push_back(std::move(nextAfter));
                }
                std::vector<std::int32_t> loadAfter(cells, -1);
                if (!advanceFerryFuelActivation(grid, input.immobileFerryOccupancy, rider,
                        entry.openingFuelByTurn[turnIdx], loadAfter, FerryFuelAction::Load,
                        embarkCell, work, nullptr, trackFuel))
                    return -1;
                fuel = loadAfter[embarkCell];
                entry.loadFuelByTurnCell.emplace(loadKey, fuel);
            }
        }
        else
        {
            const FerryHullStop launch{firstTurn, false, origin};
            const FerryHullStop pickup{ride.boardTurn, true, ride.embark};
            fuel = ferryFuelBetweenStops(input, rider, launch, pickup, launchFuel, work,
                {.finalAction = FerryFuelAction::Load});
        }
        if (rider.maxFuel <= 0)
            return fuel;
        for (auto turn = ride.boardTurn + 1; turn <= ride.unloadTurn && fuel >= 0; ++turn)
        {
            if (work != nullptr && !work->charge())
                return -1;
            if (hull.refillsTransportPassengersAtDawn)
                fuel = rider.maxFuel;
            fuel -= *rider.loadedDawnFuelBurn;
        }
        return fuel;
    }

    std::int32_t paidFerryPassengerFuelAfterMove(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t fromTurn, bool afterMovement, std::int32_t fuel, TilePoint to, std::int32_t arrival,
        const ProductionFerryWork * work, std::optional<std::int32_t> clearSourceAfterTurn)
    {
        if (fuel < 0 || !rider.dailyFuelBurn || arrival < fromTurn + afterMovement)
            return -1;
        return ferryFuelBetweenStops(input, rider, {fromTurn, afterMovement, from}, {arrival, true, to},
            fuel, work, {.clearSourceAfterTurn = clearSourceAfterTurn, .stopAtFirstArrival = true});
    }

    bool paidFerryPassengerFuelAtArrivals(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t fromTurn, bool afterMovement, std::int32_t fuel, TilePoint to,
        std::int32_t firstArrival, std::span<std::int32_t> arrivals, const ProductionFerryWork * work,
        std::optional<std::int32_t> clearSourceAfterTurn, std::span<const std::uint8_t> acquiredService,
        std::span<const ProductionFerryBoarding> bookings, bool ignoreFuel, PaidFerryArrivalPrefix * prefix,
        PaidFerryArrivalWitnesses witnesses)
    {
        if (work != nullptr && !work->charge(static_cast<std::int64_t>(arrivals.size())))
            return false;
        std::ranges::fill(arrivals, -1);
        for (auto & route : witnesses.routes)
            route.clear();
        if ((!witnesses.routes.empty() && witnesses.routes.size() != arrivals.size()) ||
            (witnesses.required && (arrivals.size() != 1 || firstArrival < fromTurn + afterMovement ||
                witnesses.required->size() != static_cast<std::size_t>(firstArrival - fromTurn - afterMovement))))
            return true;
        if (!arrivals.empty() && fuel >= 0 && (ignoreFuel || rider.dailyFuelBurn))
        {
            const auto lastArrival = firstArrival + static_cast<std::int32_t>(arrivals.size()) - 1;
            ferryFuelBetweenStops(input, rider, {fromTurn, afterMovement, from}, {lastArrival, true, to}, fuel,
                work, {.clearSourceAfterTurn = clearSourceAfterTurn, .targetArrivals = arrivals,
                       .acquiredService = acquiredService, .bookings = bookings, .ignoreFuel = ignoreFuel,
                       .stopAtFirstArrival = witnesses.routes.empty(), .prefix = prefix, .witnesses = witnesses});
        }
        return work == nullptr || !work->exhausted;
    }

    bool visitAlternatePaidFerryFootprints(const PaidFerryArrivalLeg & leg,
        std::span<const ProductionFerryMovementStop> approach, const PaidFerryFootprintVisitor & visit)
    {
        if (approach.empty())
            return true;
        const auto firstTurn = leg.fromTurn + leg.afterMovement;
        if (leg.arrival < firstTurn || approach.size() != static_cast<std::size_t>(leg.arrival - firstTurn))
            return true;
        const auto & grid = leg.input.grids[leg.rider.gridId];
        const auto width = grid.width();
        const auto cellOf = [&](TilePoint tile) { return static_cast<std::size_t>(tile.y) * width + tile.x; };
        const auto source = cellOf(leg.from);
        const auto target = cellOf(leg.to);
        const bool trackFuel = leg.rider.maxFuel > 0 && !leg.ignoreFuel;
        const auto charge = [&](std::int64_t units) { return leg.work == nullptr || leg.work->charge(units); };
        std::vector<FerryPassengerOccupation> occupied;
        if (!collectFerryClosingOccupations(leg.input, leg.bookings, grid, firstTurn, leg.arrival, leg.work, occupied))
            return false;
        DatedFerryExchanges exchanges;
        if (!collectDatedFerryExchanges(leg.input, grid, leg.bookings, firstTurn, leg.arrival, leg.work, exchanges))
            return false;
        FerryServiceDates serviceDates;
        if (trackFuel && !collectFerryServiceDates(leg.input, leg.rider, leg.bookings, leg.work, serviceDates))
            return false;
        const auto dawnFuel = [&](std::size_t cell, std::int32_t available, std::int32_t dawn) {
            if (!trackFuel || available < 0)
                return available;
            const bool acquired = (cell < leg.acquiredService.size() && leg.acquiredService[cell] != 0) ||
                ferryServiceHasBeenCaptured(serviceDates, cell, dawn);
            return paidFerryFuelAtDawn(leg.rider, cell, available, acquired);
        };
        if (!charge(leg.arrival - firstTurn + 1))
            return false;
        std::vector<std::vector<std::size_t>> closingCells(static_cast<std::size_t>(leg.arrival - firstTurn + 1));
        for (const auto & interval : occupied)
        {
            const auto begin = std::max(firstTurn, interval.begin);
            const auto end = std::min(leg.arrival + 1, interval.end);
            if (!charge(std::max(0, end - begin)))
                return false;
            for (auto turn = begin; turn < end; ++turn)
                closingCells[turn - firstTurn].push_back(cellOf(interval.tile));
        }
        for (auto & closed : closingCells)
        {
            if (!charge(static_cast<std::int64_t>(closed.size() * std::bit_width(closed.size()))))
                return false;
            std::ranges::sort(closed);
        }
        const auto endAvailable = [&](std::size_t cell, std::int32_t turn) {
            if (leg.clearSourceAfterTurn &&
                ((turn < *leg.clearSourceAfterTurn && cell != source) ||
                 (turn == *leg.clearSourceAfterTurn && cell == source)))
                return false;
            return !std::ranges::binary_search(closingCells[turn - firstTurn], cell);
        };

        using MovementKey = std::tuple<std::size_t, std::int32_t, FerryFuelAction>;
        std::map<MovementKey, std::vector<FerryActivationEndpoint>> activations;
        std::unordered_map<std::size_t, std::int32_t> sparseEndpoints;
        const auto findEndpoints = [&](std::size_t cell, std::int32_t fuel, FerryFuelAction action)
            -> const std::vector<FerryActivationEndpoint> * {
            if (!charge(1))
                return nullptr;
            const auto key = MovementKey{cell, fuel, action};
            if (const auto it = activations.find(key); it != activations.end())
                return &it->second;
            sparseEndpoints.clear();
            const FerrySingleOpening opening{cell, fuel, sparseEndpoints};
            if (!advanceFerryFuelActivation(grid, leg.input.immobileFerryOccupancy, leg.rider,
                    {}, {}, action, target, leg.work, nullptr, trackFuel, {}, {}, &opening))
                return nullptr;
            const auto count = sparseEndpoints.size();
            if (!charge(static_cast<std::int64_t>(count) * (2 + std::bit_width(count))))
                return nullptr;
            std::vector<FerryActivationEndpoint> endpoints;
            endpoints.reserve(count);
            for (const auto & [destination, remaining] : sparseEndpoints)
                endpoints.push_back({destination, remaining});
            // Match the ordinary frontier's cell traversal and tie order.
            std::ranges::sort(endpoints, {}, &FerryActivationEndpoint::cell);
            return &activations.emplace(key, std::move(endpoints)).first->second;
        };

        struct Suffix
        {
            std::vector<FerryActivationEndpoint> next;
            std::int32_t arrivalFuel{-1};
            bool deadEnd{false};
        };
        using SuffixKey = std::tuple<std::int32_t, std::size_t, std::int32_t>;
        std::map<SuffixKey, Suffix> suffixes;
        const auto findSuffix = [&](std::int32_t turn, std::size_t cell, std::int32_t fuel) -> Suffix * {
            if (!charge(1))
                return nullptr;
            const auto key = SuffixKey{turn, cell, fuel};
            if (const auto it = suffixes.find(key); it != suffixes.end())
                return &it->second;
            const bool arriving = turn == leg.arrival;
            const auto * endpoints = findEndpoints(cell, fuel, arriving ? FerryFuelAction::ActAtDestination : FerryFuelAction::WaitOrMove);
            if (endpoints == nullptr)
                return nullptr;
            const auto & forbidden = ferryExchangesOn(exchanges, turn - firstTurn);
            const auto lookupCost = std::max<std::size_t>(1, std::bit_width(closingCells[turn - firstTurn].size())) +
                2 * std::bit_width(forbidden.tiles.size());
            if (!charge(static_cast<std::int64_t>(endpoints->size() * lookupCost)))
                return nullptr;
            Suffix suffix;
            for (const auto & endpoint : *endpoints)
            {
                if (!endAvailable(endpoint.cell, turn) || forbidden.closesCycle(cell, endpoint.cell, leg.work))
                    continue;
                if (arriving)
                {
                    suffix.arrivalFuel = endpoint.fuel;
                    continue;
                }
                const auto ready = dawnFuel(endpoint.cell, endpoint.fuel, turn + 1);
                if (ready >= 0)
                    suffix.next.push_back({endpoint.cell, ready});
            }
            suffix.deadEnd = suffix.next.empty() && suffix.arrivalFuel < 0;
            return &suffixes.emplace(key, std::move(suffix)).first->second;
        };

        // Equal openings share movement and dead-end proofs. Each feasible
        // history is emitted immediately because its dated cells can differ.
        enum class FootprintResult { Interrupted, DeadEnd, Reached };
        std::vector<ProductionFerryMovementStop> stops;
        stops.reserve(approach.size());
        const auto emitSuffix = [&](auto && self, std::int32_t turn, std::size_t cell, std::int32_t fuel) -> FootprintResult {
            auto * suffix = findSuffix(turn, cell, fuel);
            if (suffix == nullptr)
                return FootprintResult::Interrupted;
            if (suffix->deadEnd)
                return FootprintResult::DeadEnd;
            if (turn == leg.arrival)
            {
                if (!charge(static_cast<std::int64_t>(stops.size())))
                    return FootprintResult::Interrupted;
                if (std::ranges::equal(stops, approach) || visit(suffix->arrivalFuel, stops))
                    return FootprintResult::Reached;
                return FootprintResult::Interrupted;
            }
            bool reached = false;
            for (const auto & endpoint : suffix->next)
            {
                stops.push_back({{static_cast<int>(endpoint.cell % width), static_cast<int>(endpoint.cell / width)}, turn});
                const auto result = self(self, turn + 1, endpoint.cell, endpoint.fuel);
                stops.pop_back();
                if (result == FootprintResult::Interrupted)
                    return result;
                reached |= result == FootprintResult::Reached;
            }
            suffix->deadEnd = !reached;
            return reached ? FootprintResult::Reached : FootprintResult::DeadEnd;
        };
        const auto openingFuel = leg.afterMovement ? dawnFuel(source, leg.fuel, firstTurn) : leg.fuel;
        return openingFuel < 0 || emitSuffix(emitSuffix, firstTurn, source, openingFuel) != FootprintResult::Interrupted;
    }

    bool paidFerryRouteCanMeetBookings(const UnifiedProductionModel & model, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t firstMove, std::int32_t deadline,
        std::span<const ProductionFerryBoarding> bookings, const ProductionFerryWork * work)
    {
        if (bookings.empty() || firstMove >= deadline || (work != nullptr && work->relaxPassengerCollisions))
            return false;
        const auto & input = UnifiedProductionInternalAccess::input(model);
        const auto & grid = input.grids[rider.gridId];
        const auto canMeet = [&](const FerryPassengerOccupation & occupied) {
            const auto end = std::min(deadline, occupied.end);
            if (end <= firstMove || occupied.begin >= deadline || !grid.onGrid(occupied.tile.x, occupied.tile.y))
                return false;
            const auto cell = static_cast<std::size_t>(occupied.tile.y) * grid.width() + occupied.tile.x;
            const auto earliest = UnifiedProductionInternalAccess::exactPaidFerryMoveTurns(model, rider, from, cell, work);
            return earliest < UNIFIED_PROD_UNREACHABLE_TURNS && firstMove + std::max(earliest - 1, 0) < end;
        };
        if (!visitFerryPassengerOccupations(input, bookings, work, [&](const FerryPassengerOccupation & occupied) {
                return !canMeet(occupied);
            }))
            return true;
        if (work != nullptr && !work->charge(static_cast<std::int64_t>(bookings.size())))
            return true;
        return std::ranges::any_of(bookings, [&](const ProductionFerryBoarding & ride) {
            return canMeet({ride.dock, ride.unloadTurn, ride.unloadTurn + 1});
        });
    }

    std::int32_t ferryLandingReleaseDeadline(const ProductionModelInput & input,
        std::span<const ProductionFerryBoarding> bookings, TilePoint landing, std::int32_t unload,
        std::int32_t release, const ProductionFerryWork * work)
    {
        if (work != nullptr && work->relaxPassengerCollisions)
            return release;
        const auto clipAt = [&](std::int32_t firstOccupied) {
            const std::int32_t clipped = std::min(release, std::max(unload, firstOccupied));
            if (clipped < release && work != nullptr)
                work->noteCollision();
            release = clipped;
        };
        if (!visitFerryPassengerOccupations(input, bookings, work, [&](const FerryPassengerOccupation & occupied) {
                if (occupied.tile == landing && occupied.end > unload)
                    clipAt(occupied.begin);
                return release > unload;
            }))
            return unload;
        if (work != nullptr && !work->charge(static_cast<std::int64_t>(bookings.size())))
            return unload;
        for (const auto & ride : bookings)
        {
            if (ride.embark == landing && ride.boardTurn > unload)
                clipAt(ride.boardTurn);
            if (ride.dock == landing && ride.unloadTurn >= unload)
            {
                const bool movesAfterPickup = ride.boardTurn == ride.unloadTurn && ride.embark != ride.dock;
                clipAt(ride.unloadTurn + (movesAfterPickup && ride.unloadTurn > unload));
            }
        }
        return release;
    }

    bool ferryPassengerOccupiesTile(const ProductionModelInput & input, std::span<const ProductionFerryBoarding> bookings,
        TilePoint tile, std::int32_t begin, std::int32_t end, const ProductionFerryWork * work)
    {
        if (end < begin || (work != nullptr && work->relaxPassengerCollisions))
            return false;
        if (!visitFerryPassengerOccupations(input, bookings, work, [&](const FerryPassengerOccupation & occupied) {
                return occupied.tile != tile || occupied.begin > end || begin >= occupied.end;
            }))
        {
            if (work != nullptr && !work->exhausted)
                work->noteCollision();
            return true;
        }
        if (work != nullptr && !work->charge(static_cast<std::int64_t>(bookings.size())))
            return true;
        const bool hitDock = std::ranges::any_of(bookings, [&](const ProductionFerryBoarding & ride) {
            return ride.dock == tile && begin <= ride.unloadTurn && ride.unloadTurn <= end;
        });
        if (hitDock && work != nullptr)
            work->noteCollision();
        return hitDock;
    }

    namespace
    {
        bool hullLeavesPickupBeforeParking(const ProductionFerryBoarding & pickup, std::int32_t parkTurn,
                                           std::span<const ProductionFerryBoarding> itinerary,
                                           const ProductionFerryWork * work)
        {
            if (pickup.unloadTurn == parkTurn && pickup.dock != pickup.embark)
                return true;
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(itinerary.size())))
                return false;
            return std::ranges::any_of(itinerary, [&](const ProductionFerryBoarding & ride) {
                return ride.hull == pickup.hull && ride.unloadTurn == parkTurn && ride.dock != pickup.embark;
            });
        }
    }

    bool visitPaidFerryPassengerVacateStops(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t firstTurn, std::int32_t departureTurn, std::int32_t fuel, bool captured,
        std::span<const ProductionFerryBoarding> committed, const ProductionFerryWork * work,
        PaidFerryVacateCache & cache, TilePoint requiredStop, const std::function<bool(TilePoint)> & visit)
    {
        if (fuel < 0 || departureTurn < firstTurn || (rider.maxFuel > 0 && !rider.dailyFuelBurn))
            return true;
        const auto & grid = input.grids[rider.gridId];
        const auto width = grid.width();
        const auto cells = static_cast<std::size_t>(width) * grid.height();
        const auto source = static_cast<std::size_t>(from.y) * width + from.x;
        FerryServiceDates serviceDates;
        if (!collectFerryServiceDates(input, rider, committed, work, serviceDates))
            return false;
        for (auto turn = firstTurn + 1; turn <= departureTurn && fuel >= 0; ++turn)
        {
            if (work != nullptr && !work->charge())
                return false;
            fuel = paidFerryFuelAtDawn(rider, source, fuel, captured || ferryServiceHasBeenCaptured(serviceDates, source, turn));
        }
        if (fuel < 0)
            return true;
        const auto key = std::pair{source, fuel};
        auto entry = cache.find(key);
        if (entry == cache.end())
        {
            if (work != nullptr && !work->charge(3 * static_cast<std::int64_t>(cells)))
                return false;
            std::vector<std::int32_t> start(cells, -1);
            std::vector<std::int32_t> end(cells);
            start[source] = fuel;
            if (!advanceFerryFuelActivation(grid, input.immobileFerryOccupancy, rider, start, end,
                    FerryFuelAction::WaitOrMove, source, work, nullptr, rider.maxFuel > 0))
                return false;
            std::vector<PaidFerryVacateEndpoint> reachable;
            for (std::size_t cell = 0; cell < cells; ++cell)
            {
                if (cell != source && end[cell] >= 0)
                    reachable.push_back({cell, end[cell]});
            }
            entry = cache.emplace(key, std::move(reachable)).first;
        }
        auto destinations = std::span(entry->second);
        if (requiredStop != INVALID_TILE)
        {
            if (!grid.onGrid(requiredStop.x, requiredStop.y))
                return true;
            const auto required = static_cast<std::size_t>(requiredStop.y) * width + requiredStop.x;
            const auto position = std::ranges::lower_bound(destinations, required, {}, &PaidFerryVacateEndpoint::cell);
            if (position == destinations.end() || position->cell != required)
                return true;
            destinations = {position, 1};
        }
        DatedFerryExchanges exchanges;
        if (!collectDatedFerryExchanges(input, grid, committed, departureTurn, departureTurn, work, exchanges))
            return false;
        const auto & order = ferryExchangesOn(exchanges, 0);
        for (const auto & destination : destinations)
        {
            const auto cell = destination.cell;
            const TilePoint stop{static_cast<int>(cell % width), static_cast<int>(cell / width)};
            if (work != nullptr && !work->charge(1 + static_cast<std::int64_t>(committed.size()) +
                    2 * static_cast<std::int64_t>(std::bit_width(order.tiles.size()))))
                return false;
            if (order.closesCycle(source, cell, work))
                continue;
            const bool hullReserved = std::ranges::any_of(committed, [&](const ProductionFerryBoarding & ride) {
                if (ride.dock == stop && departureTurn <= ride.unloadTurn)
                    return true;
                if (ride.embark != stop || ride.boardTurn < departureTurn)
                    return false;
                if (ride.boardTurn > departureTurn)
                    return true;
                return !hullLeavesPickupBeforeParking(ride, departureTurn, committed, work);
            });
            if (hullReserved || ferryPassengerOccupiesTile(input, committed, stop, departureTurn, input.horizonTurns - 1, work))
                continue;
            auto parkedFuel = destination.fuel;
            if (rider.maxFuel > 0)
            {
                for (auto turn = departureTurn + 1; turn < input.horizonTurns && parkedFuel >= 0; ++turn)
                {
                    if (work != nullptr && !work->charge())
                        return false;
                    parkedFuel = paidFerryFuelAtDawn(rider, cell, parkedFuel, ferryServiceHasBeenCaptured(serviceDates, cell, turn));
                }
            }
            if (parkedFuel >= 0 && !visit(stop))
                return false;
        }
        return true;
    }

    PaidFerryCaptureFuel paidFerryPassengerFuelThroughCapture(const ProductionModelInput & input,
        const ProductionUnitTemplate & rider, const ProductionCapturableProperty & property, std::int32_t arrival,
        std::int32_t completion, std::int32_t available, const ProductionFerryWork * work)
    {
        const auto cell = static_cast<std::size_t>(property.tile.y) * input.width + property.tile.x;
        const auto departure = property.singleTurnStepActivate ? completion + 1 : completion;
        for (auto dawn = arrival + 1; dawn < departure; ++dawn)
        {
            if (work != nullptr && !work->charge())
                return {};
            available = paidFerryFuelAtDawn(rider, cell, available);
            if (available < 0)
                return {};
            // Stationary CAPTURE uses native movement bookkeeping at path cost zero.
            available = std::max(0, available - actionFuel(rider, 0));
        }
        if (work != nullptr && !work->charge())
            return {};
        return {true, paidFerryFuelAtDawn(rider, cell, available, !property.singleTurnStepActivate)};
    }

    std::optional<ProductionFerryBoarding> findProductionFerryBoarding(
        const UnifiedProductionModel & model, const ProductionUnitTemplate & hull, TilePoint origin,
        std::int32_t firstActiveTurn, std::int32_t freeSeats, std::span<const ProductionFerryBoarding> committed,
        ProductionFerryBoarding route, std::int32_t firstBoard, std::int32_t unloadDeadline, std::int32_t sailTurns,
        bool captureOnLanding, bool refreshedPassenger, const ProductionFerryBoarding * requiredBoarding,
        const ProductionFerryVisitor * visit, const ProductionFerryWork * work, int hullTemplate)
    {
        const auto & input = UnifiedProductionInternalAccess::input(model);
        if (hull.gridId < 0 || static_cast<std::size_t>(hull.gridId) >= input.grids.size())
            return std::nullopt;
        firstBoard = std::max(firstBoard, firstActiveTurn);
        const auto boardToUnload = std::max(sailTurns - 1, static_cast<int>(refreshedPassenger));
        const auto landingHold = refreshedPassenger ? 1 : 2;
        std::int32_t firstUnload = 0;
        auto lastBoardDay = unloadDeadline - 1;
        if (requiredBoarding != nullptr)
        {
            firstBoard = std::max(firstBoard, requiredBoarding->boardTurn);
            lastBoardDay = requiredBoarding->boardTurn;
            firstUnload = requiredBoarding->unloadTurn;
            unloadDeadline = std::min(unloadDeadline, firstUnload + 1);
        }
        if (freeSeats <= 0 || firstBoard > lastBoardDay || firstBoard + boardToUnload >= unloadDeadline)
            return std::nullopt;

        const auto calendarWork = static_cast<std::int64_t>(unloadDeadline) +
            static_cast<std::int64_t>(committed.size());
        if (work != nullptr && !work->charge(calendarWork))
            return std::nullopt;

        const auto dayIndex = [](const FerryHullStop & stop) { return stop.turn + stop.afterMovement; };
        const auto travel = [&](TilePoint from, TilePoint to) {
            if (from == to)
                return 0;
            const auto cell = static_cast<std::size_t>(to.y) * input.width + to.x;
            // A nonempty move occupies one activation even on a zero-cost edge.
            return UnifiedProductionInternalAccess::exactPaidFerryMoveTurns(model, hull, from, cell, work);
        };
        const auto assignDates = [&](std::int32_t board, std::int32_t unload) {
            route.boardTurn = board;
            route.unloadTurn = unload;
            route.landingReleaseTurn = captureOnLanding ? input.horizonTurns : unload + landingHold;
            return route;
        };
        if (committed.empty() && requiredBoarding == nullptr)
        {
            const auto approach = travel(origin, route.embark);
            if ((work != nullptr && work->exhausted) || approach >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return std::nullopt;
            const auto minBoard = std::max(firstBoard, firstActiveTurn + approach);
            const auto minUnload = std::max(firstUnload, minBoard + boardToUnload);
            if (minBoard > lastBoardDay || minUnload >= unloadDeadline)
                return std::nullopt;
            if (visit == nullptr && hull.maxFuel <= 0)
                return std::optional(assignDates(minBoard, minUnload));
            const std::array<FerryHullStop, 1> originStop{{{firstActiveTurn, false, origin}}};
            for (auto unload = minUnload; unload < unloadDeadline; ++unload)
            {
                const auto maxBoard = std::min(lastBoardDay, unload - boardToUnload);
                for (auto board = maxBoard; board >= minBoard; --board)
                {
                    if (work != nullptr && !work->charge())
                        return std::nullopt;
                    auto ride = assignDates(board, unload);
                    if (!hasPaidFerryHullFuel(model, hull, hullTemplate, origin, firstActiveTurn, originStop, ride, committed, work))
                    {
                        if (work != nullptr && work->exhausted)
                            return std::nullopt;
                        continue;
                    }
                    if (visit == nullptr)
                        return ride;
                    if (!(*visit)(ride))
                        return std::nullopt;
                }
            }
            return std::nullopt;
        }
        if (committed.empty() && visit == nullptr && hull.maxFuel <= 0 &&
            (requiredBoarding == nullptr || requiredBoarding->unloadOpening == INVALID_TILE))
        {
            const auto approach = travel(origin, route.embark);
            const auto board = std::max(firstBoard, firstActiveTurn + approach);
            const auto unload = std::max(firstUnload, board + boardToUnload);
            return unload < unloadDeadline && board <= lastBoardDay
                ? std::optional(assignDates(board, unload)) : std::nullopt;
        }

        std::vector<FerryHullStop> stops{{firstActiveTurn, false, origin}};
        for (const auto & ride : committed)
        {
            if (ride.hull == route.hull)
            {
                stops.push_back({ride.boardTurn, false, ride.embark});
                if (ride.unloadOpening != INVALID_TILE)
                    stops.push_back({ride.unloadTurn, false, ride.unloadOpening});
                stops.push_back({ride.unloadTurn, true, ride.dock});
            }
        }
        std::ranges::sort(stops, ferryStopOrder);

        // Each existing pair of stops gives a continuous window in which the hull
        // can visit the new pickup or drop, with enough activations on both sides.
        const auto feasibleDays = [&](TilePoint tile, bool afterMovement) {
            std::vector<std::uint8_t> days(static_cast<std::size_t>(unloadDeadline), 0);
            for (std::size_t i = 0; i < stops.size(); ++i)
            {
                const auto & before = stops[i];
                const auto previousTravel = travel(before.tile, tile);
                if (previousTravel >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const auto lo = std::max({firstBoard, before.turn + (before.afterMovement && !afterMovement),
                                          dayIndex(before) + previousTravel - afterMovement});
                auto hi = unloadDeadline - 1;
                if (i + 1 < stops.size())
                {
                    const auto & after = stops[i + 1];
                    const auto nextTravel = travel(tile, after.tile);
                    if (nextTravel >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    hi = std::min({hi, after.turn - (!after.afterMovement && afterMovement),
                                   dayIndex(after) - nextTravel - afterMovement});
                }
                if (lo <= hi)
                    std::fill(days.begin() + lo, days.begin() + hi + 1, 1);
            }
            return days;
        };
        const auto & hullGrid = input.grids[hull.gridId];
        const auto cellOf = [&](TilePoint tile) { return static_cast<std::size_t>(tile.y) * hullGrid.width() + tile.x; };
        // The proposal anchors dawn at pickup and after its unload. The
        // latter can reveal an older hull action just beyond this calendar.
        const auto lastExchangeDay = std::min(input.horizonTurns - 1, unloadDeadline);
        DatedFerryExchanges exchanges;
        if (!collectDatedFerryExchanges(input, hullGrid, committed, firstBoard, lastExchangeDay, work, exchanges))
            return std::nullopt;
        const bool hasExchanges = std::ranges::any_of(exchanges, [](const FerryMoveOrder & order) { return !order.tiles.empty(); });
        const auto calendarSize = static_cast<std::size_t>(lastExchangeDay) + 1;
        if (hasExchanges && work != nullptr && !work->charge(2 * static_cast<std::int64_t>(calendarSize) +
                static_cast<std::int64_t>(stops.size() + committed.size())))
            return std::nullopt;
        std::vector<std::uint8_t> requiresOrderedHandoff(static_cast<std::size_t>(unloadDeadline), 0);
        std::vector<TilePoint> hullDawn(hasExchanges ? calendarSize : 0, INVALID_TILE);
        std::vector<std::vector<const ProductionFerryBoarding *>> hullDrops(hullDawn.size());
        if (hasExchanges)
        {
            for (const auto & stop : stops)
            {
                const auto day = dayIndex(stop);
                if (day >= firstBoard && day <= lastExchangeDay)
                    hullDawn[day] = stop.tile;
            }
            for (const auto & ride : committed)
            {
                if (ride.hull == route.hull && ride.unloadTurn >= firstBoard && ride.unloadTurn <= lastExchangeDay)
                    hullDrops[ride.unloadTurn].push_back(&ride);
            }
        }
        const auto preservesKnownDrops = [&](std::int32_t day, TilePoint dawn) {
            if (!hasExchanges || day > lastExchangeDay || hullDrops[day].empty())
                return true;
            const auto & order = ferryExchangesOn(exchanges, day - firstBoard);
            const auto probeCost = 1 + 4 * static_cast<std::int64_t>(std::bit_width(order.tiles.size()));
            const auto source = cellOf(dawn);
            for (const auto * ride : hullDrops[day])
            {
                if ((work != nullptr && !work->charge(probeCost)) ||
                    order.closesCycle(source, cellOf(ride->dock), work) ||
                    order.closesCycle(source, cellOf(ride->landing), work))
                    return false;
            }
            return true;
        };
        const auto ordersUnload = [&](const FerryMoveOrder & order, TilePoint opening) {
            const auto source = cellOf(opening);
            return !order.closesCycle(source, cellOf(route.dock), work) &&
                   !order.closesCycle(source, cellOf(route.landing), work);
        };
        std::optional<std::vector<std::size_t>> unloadApproaches;
        const auto collectUnloadApproaches = [&]() {
            const auto n = static_cast<std::size_t>(hullGrid.width()) * hullGrid.height();
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(n)))
                return false;
            std::vector<std::int32_t> cost(n, std::numeric_limits<std::int32_t>::max());
            using Entry = std::pair<std::int32_t, std::size_t>;
            std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> reverse;
            const auto dock = cellOf(route.dock);
            cost[dock] = 0;
            reverse.emplace(0, dock);
            unloadApproaches.emplace();
            while (!reverse.empty())
            {
                const auto [spent, cell] = reverse.top();
                reverse.pop();
                if (work != nullptr && !work->charge(spent == cost[cell] ? ENTRY_DIRECTION_COUNT : 1))
                    return false;
                if (spent != cost[cell])
                    continue;
                unloadApproaches->push_back(cell);
                if (cell != dock && !hull.ignoresCollision && cell < input.immobileFerryOccupancy.size() &&
                    (input.immobileFerryOccupancy[cell] == FerryOccupant::Hostile ||
                     input.immobileFerryOccupancy[cell] == FerryOccupant::UnknownSide))
                    continue;
                for (const auto direction : ENTRY_DIRECTIONS)
                {
                    const auto step = entryStep(direction);
                    const TilePoint before{static_cast<int>(cell % hullGrid.width()) - step.dx,
                                           static_cast<int>(cell / hullGrid.width()) - step.dy};
                    if (!hullGrid.onGrid(before.x, before.y))
                        continue;
                    const auto edge = hullGrid.uncheckedCost(cell, direction);
                    if (edge < 0 || edge > hull.movementPoints - spent)
                        continue;
                    const auto prior = cellOf(before);
                    if (spent + edge < cost[prior])
                    {
                        cost[prior] = spent + edge;
                        reverse.emplace(cost[prior], prior);
                    }
                }
            }
            return true;
        };
        const auto visitUnloadOpenings = [&](std::int32_t board, std::int32_t unload, const auto & accept) {
            if (hasExchanges && (!preservesKnownDrops(board, route.embark) || !preservesKnownDrops(unload + 1, route.dock)))
            {
                if (work != nullptr)
                    work->noteCollision();
                return true;
            }
            const auto & order = ferryExchangesOn(exchanges, unload - firstBoard);
            if (work != nullptr && !work->charge(4 * static_cast<std::int64_t>(std::bit_width(order.tiles.size()))))
                return false;
            const auto knownOpening = board == unload ? route.embark : (hasExchanges ? hullDawn[unload] : INVALID_TILE);
            const auto forcedOpening = requiredBoarding == nullptr ? INVALID_TILE : requiredBoarding->unloadOpening;
            if (forcedOpening == INVALID_TILE)
            {
                if (knownOpening != INVALID_TILE)
                {
                    if (!ordersUnload(order, knownOpening))
                    {
                        if (work != nullptr)
                            work->noteCollision();
                        return true;
                    }
                    return accept(INVALID_TILE);
                }
                if (!requiresOrderedHandoff[unload] && !order.hasDeparture(cellOf(route.dock)) &&
                    !order.hasDeparture(cellOf(route.landing)))
                    return accept(INVALID_TILE);
            }
            else if (!hullGrid.onGrid(forcedOpening.x, forcedOpening.y) ||
                (knownOpening != INVALID_TILE && forcedOpening != knownOpening))
                return true;

            // Find a concrete vacant dawn tile for the last movement. The
            // reverse scan is bounded only by the live MP for this activation.
            if (!unloadApproaches && !collectUnloadApproaches())
                return false;
            FerryHullStop previous{board, false, route.embark};
            for (const auto & stop : stops)
            {
                if (dayIndex(stop) > unload)
                    break;
                if (ferryStopOrder(previous, stop))
                    previous = stop;
            }
            std::vector<FerryPassengerOccupation> priorClosing;
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(stops.size())))
                return false;
            if (!visitFerryPassengerOccupations(input, committed, work, [&](const FerryPassengerOccupation & interval) {
                    if (unload > interval.begin && unload <= interval.end)
                        priorClosing.push_back(interval);
                    return true;
                }))
                return false;
            for (const auto cell : *unloadApproaches)
            {
                if (work != nullptr && !work->charge(1 + static_cast<std::int64_t>(priorClosing.size() + committed.size())))
                    return false;
                const TilePoint opening{static_cast<int>(cell % hullGrid.width()), static_cast<int>(cell / hullGrid.width())};
                if ((forcedOpening != INVALID_TILE && opening != forcedOpening) ||
                    (knownOpening != INVALID_TILE && opening != knownOpening) ||
                    (opening != previous.tile && cell < input.immobileFerryOccupancy.size() &&
                     input.immobileFerryOccupancy[cell] != FerryOccupant::Empty) ||
                    std::ranges::any_of(committed, [&](const ProductionFerryBoarding & ride) {
                        return ride.hull != route.hull &&
                               ((ride.boardTurn == unload && ride.embark == opening) ||
                                (ride.unloadTurn == unload - 1 && ride.dock == opening) ||
                                (ride.unloadTurn == unload && ride.unloadOpening == opening));
                    }) || travel(previous.tile, opening) > unload - dayIndex(previous))
                    continue;
                if (std::ranges::any_of(priorClosing, [&](const FerryPassengerOccupation & interval) { return interval.tile == opening; }) ||
                    !ordersUnload(order, opening) || !preservesKnownDrops(unload, opening))
                {
                    if (work != nullptr)
                        work->noteCollision();
                    continue;
                }
                if (!accept(opening))
                    return false;
            }
            return true;
        };
        auto boardable = feasibleDays(route.embark, false);
        auto unloadable = feasibleDays(route.dock, true);
        std::vector<int> occupiedDelta(static_cast<std::size_t>(unloadDeadline) + 1, 0);
        std::vector<int> landingDelta(static_cast<std::size_t>(unloadDeadline) + 1, 0);
        std::vector<int> pickupVetoDelta(landingDelta.size(), 0);
        std::vector<int> dropVetoDelta(landingDelta.size(), 0);
        std::vector<std::uint8_t> mustLeavePickup(static_cast<std::size_t>(unloadDeadline), 0);
        for (const auto & ride : committed)
        {
            if (ride.hull == route.hull && ride.boardTurn < unloadDeadline)
            {
                ++occupiedDelta[ride.boardTurn];
                --occupiedDelta[std::min(unloadDeadline, ride.unloadTurn + 1)];
            }
            const auto closeDay = [&](std::vector<std::uint8_t> & open, std::int32_t day) {
                if (day >= 0 && day < unloadDeadline)
                    open[day] = 0;
            };
            if (ride.hull != route.hull)
            {
                if (ride.embark == route.embark)
                    closeDay(boardable, ride.boardTurn);
                // An unload ends the hull's activation there. It still occupies the tile at the next dawn.
                if (ride.dock == route.embark)
                    closeDay(boardable, ride.unloadTurn + 1);
                if (ride.unloadOpening == route.embark)
                    closeDay(boardable, ride.unloadTurn);
                if (route.dock == ride.embark)
                    closeDay(unloadable, ride.boardTurn - 1);
                if (route.dock == ride.unloadOpening)
                    closeDay(unloadable, ride.unloadTurn - 1);
                if (ride.dock == route.dock)
                    closeDay(unloadable, ride.unloadTurn);
            }
            if (work != nullptr && work->relaxPassengerCollisions)
                continue;
            const auto avoidOccupiedLanding = [&](std::int32_t from, std::int32_t until) {
                const auto start = captureOnLanding ? 0 : std::max(0, from - landingHold + 1);
                const auto end = std::min(unloadDeadline, until);
                if (start < end)
                {
                    ++landingDelta[start];
                    --landingDelta[end];
                }
            };
            const auto afterDeparture = [&](TilePoint tile, std::int32_t begin, std::int32_t end, bool canLeave) {
                const auto departure = end - 1;
                if (!canLeave || (tile != route.landing && tile != route.dock) ||
                    departure <= begin || departure < firstBoard || departure >= unloadDeadline)
                    return end;
                const auto & order = ferryExchangesOn(exchanges, departure - firstBoard);
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(std::bit_width(order.tiles.size()))))
                    return end;
                if (order.hasDeparture(cellOf(tile)))
                {
                    requiresOrderedHandoff[departure] = 1;
                    return departure;
                }
                return end;
            };
            const auto landingEnd = afterDeparture(ride.landing, ride.unloadTurn, ride.landingReleaseTurn,
                                                   ride.landingReleaseTurn < input.horizonTurns);
            if (ride.landing == route.landing)
                avoidOccupiedLanding(ride.unloadTurn, landingEnd);
            if (ride.dock == route.landing)
            {
                if (!captureOnLanding && ride.boardTurn == ride.unloadTurn && ride.embark != ride.dock)
                {
                    if (ride.unloadTurn >= 0 && ride.unloadTurn < unloadDeadline &&
                        unloadable[ride.unloadTurn] != 0 && work != nullptr)
                        work->noteCollision();
                    closeDay(unloadable, ride.unloadTurn);
                }
                else
                    avoidOccupiedLanding(ride.unloadTurn, ride.unloadTurn + 1);
            }
            if (ride.embark == route.landing && ride.boardTurn > 0)
                avoidOccupiedLanding(ride.boardTurn, ride.boardTurn);
            const auto vetoDuring = [&](std::vector<int> & delta, std::int32_t begin, std::int32_t until) {
                const auto end = std::min(unloadDeadline, until);
                if (begin < end)
                {
                    ++delta[begin];
                    --delta[end];
                }
            };
            const auto reserveAfterMovement = [&](TilePoint tile, std::int32_t begin, std::int32_t end, bool canLeave = false) {
                const auto closingEnd = afterDeparture(tile, begin, end, canLeave);
                if (tile == route.landing)
                    avoidOccupiedLanding(begin, closingEnd);
                if (tile == route.embark)
                {
                    if (begin >= 0 && begin < unloadDeadline)
                    {
                        mustLeavePickup[begin] = 1;
                    }
                    vetoDuring(pickupVetoDelta, begin + 1, end);
                }
                if (tile == route.dock)
                    vetoDuring(dropVetoDelta, begin, closingEnd);
            };
            if (ride.landing == route.embark)
                vetoDuring(pickupVetoDelta, ride.unloadTurn + 1, ride.landingReleaseTurn);
            if (ride.landing == route.dock)
                vetoDuring(dropVetoDelta, ride.unloadTurn, landingEnd);
            if (ride.vacateStop != INVALID_TILE)
                reserveAfterMovement(ride.vacateStop, ride.landingReleaseTurn - 1, input.horizonTurns);
            if (work != nullptr && !work->charge(static_cast<std::int64_t>(ride.captures.size())))
                return std::nullopt;
            for (std::size_t index = 0; index < ride.captures.size(); ++index)
            {
                const auto & capture = ride.captures[index];
                if (capture.property < input.properties.size())
                    reserveAfterMovement(input.properties[capture.property].tile, capture.arrivalTurn,
                        std::min(input.horizonTurns, capture.releaseTurn), capture.releaseTurn < input.horizonTurns);
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(capture.approach.size())))
                    return std::nullopt;
                for (const auto & stop : capture.approach)
                    reserveAfterMovement(stop.tile, stop.turn, stop.turn + 1);
            }
        }
        int blockedPickup = 0;
        int blockedDrop = 0;
        for (std::int32_t day = 0; day < unloadDeadline; ++day)
        {
            blockedPickup += pickupVetoDelta[day];
            blockedDrop += dropVetoDelta[day];
            if (blockedPickup > 0)
            {
                if (boardable[day] != 0 && work != nullptr)
                    work->noteCollision();
                boardable[day] = 0;
            }
            if (blockedDrop > 0)
            {
                if (unloadable[day] != 0 && work != nullptr)
                    work->noteCollision();
                unloadable[day] = 0;
            }
        }
        std::int32_t aboard = 0;
        std::int32_t blockedLanding = 0;
        std::int32_t lastFull = -1;
        std::int32_t lastBoard = -1;
        std::vector<std::int32_t> pickupDays;
        for (std::int32_t unload = 0; unload < unloadDeadline; ++unload)
        {
            aboard += occupiedDelta[unload];
            blockedLanding += landingDelta[unload];
            if (aboard >= freeSeats)
                lastFull = unload;
            const auto board = unload - boardToUnload;
            if (board >= firstBoard && board <= lastBoardDay && boardable[board])
            {
                lastBoard = board;
                pickupDays.push_back(board);
            }
            if (unload < firstUnload || lastBoard <= lastFull || blockedLanding || !unloadable[unload])
            {
                if (unload >= firstUnload && lastBoard > lastFull && blockedLanding > 0 &&
                    unloadable[unload] != 0 && work != nullptr)
                {
                    work->noteCollision();
                }
                continue;
            }
            for (auto day = pickupDays.rbegin(); day != pickupDays.rend() && *day > lastFull; ++day)
            {
                if (work != nullptr && !work->charge())
                    return std::nullopt;
                std::optional<ProductionFerryBoarding> first;
                const auto more = visitUnloadOpenings(*day, unload, [&](TilePoint opening) {
                    auto ride = assignDates(*day, unload);
                    ride.unloadOpening = opening;
                    if (mustLeavePickup[*day] && !hullLeavesPickupBeforeParking(ride, *day, committed, work))
                    {
                        if (work != nullptr)
                            work->noteCollision();
                        return true;
                    }
                    if (!hasPaidFerryHullFuel(model, hull, hullTemplate, origin, firstActiveTurn, stops, ride, committed, work))
                        return work == nullptr || !work->exhausted;
                    if (visit == nullptr)
                    {
                        first = std::move(ride);
                        return false;
                    }
                    return (*visit)(ride);
                });
                if (first)
                    return first;
                if (!more)
                    return std::nullopt;
            }
        }
        return std::nullopt;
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
            total += combatBonusCaptureValue(
                prop.tile, prop.enemyCapperTurn, m_input.horizonTurns, true, !prop.singleTurnStepActivate);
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
        TilePoint originTile = fromTile;
        if (fromSite && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_input.sites.size())
            originTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        const auto & grid = m_input.grids[static_cast<std::size_t>(effGrid)];
        const std::vector<std::int32_t> * tsPtr = nullptr;
        if (grid.maxEdgeCost() > 1 && originTile != INVALID_TILE && tmpl.movementPoints > 0)
            tsPtr = getTurnSteppedTurns(effGrid, originTile, tmpl.movementPoints);
        const std::int32_t effMp = std::max<std::int32_t>(1, tmpl.movementPoints);
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
        const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
        const int x0 = std::max(0, enemyTile.x - scanMaxR);
        const int x1 = std::min(m_input.width - 1, enemyTile.x + scanMaxR);
        const int y0 = std::max(0, enemyTile.y - scanMaxR);
        const int y1 = std::min(m_input.height - 1, enemyTile.y + scanMaxR);
        std::int32_t bestTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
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
                if (idx >= fwd.size() || fwd[idx] >= std::numeric_limits<std::int32_t>::max())
                    continue;
                const std::int32_t c = fwd[idx];
                std::int32_t turns = c == 0 ? 0 : (c + effMp - 1) / effMp;
                if (tsPtr != nullptr && idx < tsPtr->size())
                    turns = (*tsPtr)[idx];
                if (turns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                if (turns < bestTurns || (turns == bestTurns && c < bestCost))
                {
                    bestTurns = turns;
                    bestCost = c;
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
