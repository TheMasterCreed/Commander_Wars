#pragma once

#include "ai/coordinator/unifiedteamsearch.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "tests/coordinator_ai/propertystockdiagnosticfixture.h"
#include "tests/coordinator_ai/unifiedteamvaluetests.h"
#include <array>
#include <vector>

namespace UnifiedTeamValueTests
{
    using namespace Coordinator;

    ProductionUnitTemplate makeAvTmpl(const QString & id, MilliFunds cost, int move, int minR, int maxR, int ammo,
                                      bool moveFire, bool cap, const std::vector<double> & vsTmpl);
    std::vector<ProductionUnitTemplate> buildAv20Templates();
    ProductionModelInput buildAv20D6Input();
    KnownUnit makeKnown(TilePoint t, int owner, int mv, int minR, int maxR, bool weapons, bool moveFire, bool air);
    CombatPawn makePawn(qint32 eid, TilePoint t, int mv, MilliFunds cost, bool enemy, bool air, int gridId, int travGrid);
    CandidateBundle makePosCand(int uIdx, TilePoint orig, TilePoint dest, MilliFunds uCost);

    void runShard01(ExpectFn expect);
    void runShard02(ExpectFn expect);
    void runShard03(ExpectFn expect);
    void runShard04(ExpectFn expect);
    void runShard05(ExpectFn expect);
    void runShard06(ExpectFn expect);
    void runShard07(ExpectFn expect);
    void runShard08(ExpectFn expect);
    void runShard09(ExpectFn expect);
}
