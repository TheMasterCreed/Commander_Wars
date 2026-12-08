#pragma once

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/combatforecast.h"

namespace Coordinator
{
    struct HeadquartersTerrainTurn
    {
        bool newDay{};
        bool hasStartOfTurn{};
    };

    // A stationary enemy capture consumes the first opposing action. Its
    // carry belongs to this actor on this square and its rate uses HP after
    // our actual orders, before any optional opposing shot or counter.
    inline bool completesStandingHeadquartersCapture(int afterOwnHp,int captureRate,int carry,
                                                     int threshold,bool gainedHeadquarters,
                                                     HeadquartersTerrainTurn terrainTurn={})
    {
        // On a new day the engine may run the terrain action before the
        // incoming player moves. It can alter this unit's actual capture rate.
        return !(terrainTurn.newDay && terrainTurn.hasStartOfTurn) &&
               !gainedHeadquarters && afterOwnHp>0 && captureRate>0 && threshold>0 &&
               static_cast<std::int64_t>(captureRate)+carry>=threshold;
    }

    enum class OpeningHqFinish { NoFinish, Unverified, Proved };

    inline OpeningHqFinish openingHqFinish(int hp,int rate,int carry,int threshold,bool gainedHq,
                                           HeadquartersTerrainTurn terrain,bool authenticated)
    {
        if(!completesStandingHeadquartersCapture(hp,rate,carry,threshold,gainedHq))
            return OpeningHqFinish::NoFinish;
        if(!authenticated || (terrain.newDay && terrain.hasStartOfTurn))
            return OpeningHqFinish::Unverified;
        return OpeningHqFinish::Proved;
    }
}
