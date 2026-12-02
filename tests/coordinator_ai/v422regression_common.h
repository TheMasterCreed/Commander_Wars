#pragma once

#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/unifiedteamsearch.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "tests/coordinator_ai/propertystockdiagnosticfixture.h"
#include "tests/coordinator_ai/v422regressiontests.h"
#include <array>
#include <cmath>
#include <vector>

namespace V422RegressionTests
{
    using namespace Coordinator;

    KnownUnit makeKnownUnit(TilePoint t, int owner, int mv, int minR, int maxR,
                            bool weapons, bool moveFire, int hpSteps = UNIT_HP_STEPS);
    CombatPawn makePawn(int uid, TilePoint t, int mv, MilliFunds cost, bool enemy,
                        double realHp = static_cast<double>(UNIT_HP_STEPS));
    CandidateBundle makePosBundle(int uid, TilePoint orig, TilePoint dst, MilliFunds cost,
                                  double realHp, MilliFunds exposure = 0,
                                  std::vector<int> shooters = {});

    void runShard01(ExpectFn expect);
    void runShard02(ExpectFn expect);
    void runShard03(ExpectFn expect);
    void runShard04(ExpectFn expect);
    void runShard05(ExpectFn expect);
    void runShard06(ExpectFn expect);
    void runShard07(ExpectFn expect);
    void runShard08(ExpectFn expect);
    void runShard09(ExpectFn expect);
    void runShard10(ExpectFn expect);
    void runShard11(ExpectFn expect);
    void runShard12(ExpectFn expect);
}
