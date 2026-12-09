#include "ai/coordinator/replyfactsbuilder.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>

#include <QHash>

#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/coordinatorcommon.h"

#include "game/building.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/mapentityindex.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/weather.h"

namespace
{
    using Clock = std::chrono::steady_clock;
    // A counter answers an adjacent shot.
    constexpr std::int32_t COUNTER_DISTANCE = 1;
    constexpr std::size_t INITIAL_ACTOR_TABLE_CAPACITY = 64;
    constexpr std::size_t INITIAL_COST_TABLE_CAPACITY = 32;
    constexpr std::uint64_t HASH_INC = 0x9e3779b97f4a7c15ULL;
    constexpr std::uint64_t HASH_MUL1 = 0xbf58476d1ce4e5b9ULL;
    constexpr std::uint64_t HASH_MUL2 = 0x94d049bb133111ebULL;
    constexpr int HASH_SHIFT_A = 30;
    constexpr int HASH_SHIFT_B = 27;
    constexpr int HASH_SHIFT_C = 31;

    std::uint64_t mixHash(std::uint64_t acc, std::uint64_t value) noexcept
    {
        std::uint64_t z = acc ^ (value + HASH_INC);
        z = (z ^ (z >> HASH_SHIFT_A)) * HASH_MUL1;
        z = (z ^ (z >> HASH_SHIFT_B)) * HASH_MUL2;
        return z ^ (z >> HASH_SHIFT_C);
    }

    std::uint64_t hashActorCoords(std::int32_t actorIndex, std::int32_t x, std::int32_t y) noexcept
    {
        std::uint64_t h = mixHash(0, static_cast<std::uint64_t>(static_cast<std::uint32_t>(actorIndex)));
        h = mixHash(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)));
        return mixHash(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(y)));
    }

    bool ownerHasCombatBonusBuilding(MapEntityIndex & entityIndex, const Player* pOwner)
    {
        for (Building* pB : entityIndex.ownedBuildingsWithCallback(pOwner, BuildingBonusCallback::GetOffensiveBonus))
        {
            if (pB != nullptr && pB->getOffensiveBonus() != 0)
            {
                return true;
            }
        }
        for (Building* pB : entityIndex.ownedBuildingsWithCallback(pOwner, BuildingBonusCallback::GetDefensiveBonus))
        {
            if (pB != nullptr && pB->getDefensiveBonus() != 0)
            {
                return true;
            }
        }
        return false;
    }
}

namespace Coordinator
{
    bool mapHasCombatModifiers(GameMap & map)
    {
        const qint32 playerCount = map.getPlayerCount();
        for (qint32 pid = 0; pid < playerCount; ++pid)
        {
            Player * pPlayer = map.getPlayer(pid);
            if (pPlayer == nullptr || pPlayer->getIsDefeated())
            {
                continue;
            }
            const qint32 maxCo = pPlayer->getMaxCoCount();
            for (qint32 slot = 0; slot < maxCo; ++slot)
            {
                if (pPlayer->getCO(static_cast<quint8>(slot)) != nullptr)
                {
                    return true;
                }
            }
        }
        GameRules * pRules = map.getGameRules();
        if (pRules != nullptr)
        {
            if (pRules->getRankingSystem())
            {
                return true;
            }
            if (Weather * pWeather = pRules->getCurrentWeather();
                pWeather != nullptr && (pWeather->getOffensiveModifier() != 0 || pWeather->getDefensiveModifier() != 0))
            {
                return true;
            }
        }
        MapEntityIndex & entityIndex = map.getEntityIndex();
        if (ownerHasCombatBonusBuilding(entityIndex, nullptr))
        {
            return true;
        }
        for (qint32 pid = 0; pid < playerCount; ++pid)
        {
            Player * pPlayer = map.getPlayer(pid);
            if (pPlayer != nullptr && ownerHasCombatBonusBuilding(entityIndex, pPlayer))
            {
                return true;
            }
        }
        return false;
    }
    CaptureDamageFormula damageFormula(GameEnums::DamageFormula formula)
    {
        switch (formula)
        {
            case GameEnums::DamageFormula_AdvanceWars1_3:
                return CaptureDamageFormula::AdvanceWars1To3;
            case GameEnums::DamageFormula_AdvanceWars4:
                break;
        }
        return CaptureDamageFormula::AdvanceWars4;
    }

    double coScaledBaseDamage(GameMap & map, CaptureDamageFormula formula,
                              Unit & attacker, QPoint atkPos, Unit & defender, QPoint defPos,
                              double rawBase, bool isDefender)
    {
        if (rawBase <= 0.0)
            return rawBase;
        const qint32 offBonus = attacker.getBonusOffensive(
            nullptr, atkPos, &defender, defPos, isDefender, GameEnums::LuckDamageMode_Average);
        qint32 defBonus = defender.getBonusDefensive(
            nullptr, defPos, &attacker, atkPos, !isDefender, GameEnums::LuckDamageMode_Average);
        GameRules * pRules = map.getGameRules();
        if (defender.useTerrainDefense() && defender.getTerrain() != nullptr && map.onMap(defPos.x(), defPos.y()))
        {
            qreal hpMalus = 1.0;
            if (pRules != nullptr && pRules->getHpDefenseReduction())
                hpMalus = static_cast<qreal>(defender.getHpRounded()) / Unit::MAX_UNIT_HP;
            const qint32 perStar = pRules != nullptr ? pRules->getTerrainDefense() : 0;
            defBonus -= static_cast<qint32>(defender.getTerrainDefense(defPos.x(), defPos.y()) * perStar * hpMalus);
        }
        return scaleCombatDamage(formula, rawBase, offBonus, defBonus);
    }

    // building.js repairs and resupplies a unit on its owner's building at that owner's turn start.
    bool ownBuildingAt(GameMap & map, const TilePoint & tile, std::int32_t ownerId)
    {
        Terrain* pTerrain = map.getTerrain(tile.x, tile.y);
        Building* pBuilding = pTerrain == nullptr ? nullptr : pTerrain->getBuilding();
        return pBuilding != nullptr && pBuilding->getOwner() != nullptr &&
               pBuilding->getOwner()->getPlayerID() == ownerId;
    }

    ReplyBoard replyBoardOf(const BattlefieldKnowledge & knowledge)
    {
        ReplyBoard board{.width = knowledge.width(), .height = knowledge.height()};
        const std::vector<KnownUnit> & units = knowledge.units();
        for (std::size_t index = 0; index < units.size(); ++index)
        {
            const KnownUnit & unit = units[index];
            const Relation relation = knowledge.relation(unit.ownerId);
            if (!blocksEnemyFiringTile(relation, unit.carrier != KnownUnit::NO_CARRIER))
            {
                continue;
            }
            if (relation == Relation::Allied)
            {
                ++board.alliedOccupants;
            }
            board.standing.push_back(OccupantAt{static_cast<std::int32_t>(index), TilePoint{unit.x, unit.y}});
        }
        return board;
    }

    ReplyFactsBuilder::ReplyFactsBuilder(GameMap & map, const BattlefieldKnowledge & knowledge,
                                         const AttackOpportunityField & enemyReach,
                                         std::span<const PropertyFacts> properties,
                                         const PropertyStockField & propertyStock, DamageOracle & oracle)
        : m_map(map),
          m_knowledge(knowledge),
          m_enemyReach(enemyReach),
          m_properties(properties),
          m_propertyStock(propertyStock),
          m_oracle(oracle),
          m_emptyBoard(knowledge.width(), knowledge.height(), {}, {}),
          m_width(knowledge.width()),
          m_height(knowledge.height()),
          m_tiles(static_cast<std::size_t>(std::max<std::int32_t>(0, knowledge.width())) *
                  static_cast<std::size_t>(std::max<std::int32_t>(0, knowledge.height()))),
          m_tileBaseDefense(static_cast<std::size_t>(std::max<std::int32_t>(0, knowledge.width())) *
                            static_cast<std::size_t>(std::max<std::int32_t>(0, knowledge.height())), -1),
          m_hasCombatModifiers(mapHasCombatModifiers(map)),
          m_profileTimings(std::getenv("COW_UNIFIED_PROFILE") != nullptr)
    {
        if (GameRules * pRules = m_map.getGameRules(); pRules != nullptr)
        {
            m_hasRulesCache = true;
            m_ruleDefensePerStar = pRules->getTerrainDefense();
            m_ruleHpScaled = pRules->getHpDefenseReduction();
            m_ruleFormula = damageFormula(pRules->getDamageFormula());
        }
    }

    const KnownUnit & ReplyFactsBuilder::known(std::int32_t knowledgeIndex) const
    {
        return m_knowledge.units()[static_cast<std::size_t>(knowledgeIndex)];
    }

    std::shared_ptr<const ReplyTileFacts> ReplyFactsBuilder::tileFacts(const TilePoint & target)
    {
        const auto started = m_profileTimings ? Clock::now() : Clock::time_point{};
        std::shared_ptr<const ReplyTileFacts> facts = cachedTileFacts(target);
        if (m_profileTimings)
            m_stats.nanos += nanosSince(started);
        return facts;
    }

    std::shared_ptr<const ReplyTileFacts> ReplyFactsBuilder::cachedTileFacts(const TilePoint & target)
    {
        const bool inBounds = target.x >= 0 && target.y >= 0 && target.x < m_width && target.y < m_height;
        const std::size_t slot = inBounds
            ? static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_width) + static_cast<std::size_t>(target.x)
            : 0;
        if (inBounds && m_tiles[slot] != nullptr)
        {
            return m_tiles[slot];
        }
        auto facts = std::make_shared<ReplyTileFacts>();
        facts->target = target;
        forEachEnemyShot(m_knowledge.units(), m_enemyReach, target, NO_UNIT, 0, [&](const EnemyShot & shot)
        {
            if (shot.distance != NO_SHOT_DISTANCE)
            {
                facts->shooters.push_back(shooterFacts(shot, target));
            }
        });
        ++m_stats.tileFacts;
        if (inBounds)
        {
            m_tiles[slot] = facts;
        }
        return facts;
    }

    std::shared_ptr<const ReplyFacts> ReplyFactsBuilder::findActorFacts(const ActorKey & key) const
    {
        if (m_actors.empty())
        {
            return nullptr;
        }
        const std::size_t mask = m_actors.size() - 1;
        std::size_t slot = static_cast<std::size_t>(hashActorCoords(key.actorIndex, key.x, key.y)) & mask;
        while (m_actors[slot].occupied)
        {
            if (m_actors[slot].key == key)
            {
                return m_actors[slot].value;
            }
            slot = (slot + 1) & mask;
        }
        return nullptr;
    }

    void ReplyFactsBuilder::insertActorFacts(const ActorKey & key, const std::shared_ptr<const ReplyFacts> & value)
    {
        if (m_actors.empty())
        {
            m_actors.resize(INITIAL_ACTOR_TABLE_CAPACITY);
        }
        else if ((m_actorCount + 1) * 2 > m_actors.size())
        {
            std::vector<ActorEntry> next(m_actors.size() * 2);
            const std::size_t nextMask = next.size() - 1;
            for (ActorEntry & entry : m_actors)
            {
                if (!entry.occupied)
                {
                    continue;
                }
                std::size_t slot =
                    static_cast<std::size_t>(hashActorCoords(entry.key.actorIndex, entry.key.x, entry.key.y)) & nextMask;
                while (next[slot].occupied)
                {
                    slot = (slot + 1) & nextMask;
                }
                next[slot] = std::move(entry);
            }
            m_actors.swap(next);
        }
        const std::size_t mask = m_actors.size() - 1;
        std::size_t slot = static_cast<std::size_t>(hashActorCoords(key.actorIndex, key.x, key.y)) & mask;
        while (m_actors[slot].occupied)
        {
            if (m_actors[slot].key == key)
            {
                m_actors[slot].value = value;
                return;
            }
            slot = (slot + 1) & mask;
        }
        m_actors[slot].occupied = true;
        m_actors[slot].key = key;
        m_actors[slot].value = value;
        ++m_actorCount;
    }

    MilliFunds ReplyFactsBuilder::cachedBaseCost(const QString & unitId)
    {
        const std::uint64_t h = mixHash(0, static_cast<std::uint64_t>(qHash(unitId)));
        if (!m_baseCosts.empty())
        {
            const std::size_t mask = m_baseCosts.size() - 1;
            std::size_t slot = static_cast<std::size_t>(h) & mask;
            while (m_baseCosts[slot].occupied)
            {
                if (m_baseCosts[slot].unitId == unitId)
                {
                    return m_baseCosts[slot].cost;
                }
                slot = (slot + 1) & mask;
            }
        }
        // getBaseCosts answers -1 for a type without a cost.
        const MilliFunds cost = toMilliFunds(std::max(Unit::getBaseCosts(unitId, &m_map), 0));
        if (m_baseCosts.empty())
        {
            m_baseCosts.resize(INITIAL_COST_TABLE_CAPACITY);
        }
        else if ((m_baseCostCount + 1) * 2 > m_baseCosts.size())
        {
            std::vector<BaseCostEntry> next(m_baseCosts.size() * 2);
            const std::size_t nextMask = next.size() - 1;
            for (BaseCostEntry & entry : m_baseCosts)
            {
                if (!entry.occupied)
                {
                    continue;
                }
                std::size_t slot =
                    static_cast<std::size_t>(mixHash(0, static_cast<std::uint64_t>(qHash(entry.unitId)))) & nextMask;
                while (next[slot].occupied)
                {
                    slot = (slot + 1) & nextMask;
                }
                next[slot] = std::move(entry);
            }
            m_baseCosts.swap(next);
        }
        const std::size_t mask = m_baseCosts.size() - 1;
        std::size_t slot = static_cast<std::size_t>(h) & mask;
        while (m_baseCosts[slot].occupied)
        {
            slot = (slot + 1) & mask;
        }
        m_baseCosts[slot].occupied = true;
        m_baseCosts[slot].unitId = unitId;
        m_baseCosts[slot].cost = cost;
        ++m_baseCostCount;
        return cost;
    }

    ReplyShooterFacts ReplyFactsBuilder::shooterFacts(const EnemyShot & shot, const TilePoint & target)
    {
        const AttackerSpec & spec = m_enemyReach.attacker(shot.slot);
        const KnownUnit & unit = known(shot.unitIndex);
        ReplyShooterFacts shooter{
            .slot = shot.slot,
            .shooterIndex = shot.unitIndex,
            .tile = shot.tile,
            .dayStartHpSteps = shot.hpSteps,
            .distance = shot.distance,
            .live = liveUnitFor(m_map, unit) != nullptr,
            .direct = spec.canMoveAndFire,
            .onOwnBuilding = ownBuildingAt(m_map, TilePoint{unit.x, unit.y}, unit.ownerId),
            .mustMove = shooterMustMove(shot.tile, target, spec.minRange, spec.maxRange),
        };
        if (spec.canMoveAndFire)
        {
            const DistanceField & reach = m_enemyReach.reach(shot.slot);
            shooter.firingTiles = orderedFiringTiles(
                FiringRange{.target = target, .minRange = spec.minRange, .maxRange = spec.maxRange}, m_emptyBoard,
                [&](std::int32_t x, std::int32_t y)
                {
                    return reach.reachable(x, y, spec.movementPoints) ? reach.distance(x, y) : UNREACHABLE;
                });
        }
        priceShooter(shooter);
        return shooter;
    }

    // Every shooter is priced at its type's base cost, one scale for all, so no enemy unit runs a script.
    void ReplyFactsBuilder::priceShooter(ReplyShooterFacts & shooter)
    {
        const std::int32_t index = shooter.shooterIndex;
        const KnownUnit & unit = known(index);
        shooter.cost = cachedBaseCost(unit.unitId);
        const TilePoint tile{unit.x, unit.y};
        const std::int32_t propertyIndex = m_propertyStock.propertyIndexAt(tile);
        const std::int32_t slot = m_propertyStock.columnSlotAt(tile);
        if (propertyIndex == NO_PROPERTY_INDEX || slot == NO_STOCK_COLUMN)
        {
            return;
        }
        const PropertyFacts & facts = m_properties[static_cast<std::size_t>(propertyIndex)];
        shooter.interruption = captureInterruption(
            shooterCapturingHere(facts.capturerIndex, facts.capturePoints, index), shooter.mustMove);
        if (shooter.interruption == CaptureInterruption::None)
        {
            return;
        }
        const std::int32_t horizonTurns = m_propertyStock.horizonTurns();
        const PropertyStockColumn & column = m_propertyStock.enemyColumn(slot);
        const std::int32_t points = m_propertyStock.capturePointsToCapture();
        shooter.captureCost = scalePaybackToRelevanceHorizon(
            forgoneCaptureStream(column, facts.capturePoints, unit.captureRate, shooter.interruption,
                                 points, horizonTurns),
            horizonTurns);
        const std::int32_t row = m_propertyStock.enemyRowOf(index);
        if (row != NO_STOCK_ROW)
        {
            shooter.stockAgrees = captureStreamInPlace(column, facts.capturePoints, unit.captureRate, points,
                                                       horizonTurns) == m_propertyStock.enemyWeight(row, slot);
        }
    }

    TerrainDefenseRule projectedTerrainRule(GameMap &m_map, Unit &actor, const TilePoint &tile)
    {
        TerrainDefenseRule rule;
        rule.luck = REPLY_TERRAIN_LUCK;
        GameRules* pRules = m_map.getGameRules();
        Terrain* pTerrain = m_map.getTerrain(tile.x, tile.y);
        if (pRules == nullptr || pTerrain == nullptr)
        {
            return rule;
        }
        rule.defensePerStar = pRules->getTerrainDefense();
        rule.hpScaled = pRules->getHpDefenseReduction();
        rule.formula = damageFormula(pRules->getDamageFormula());
        if (actor.useTerrainDefense())
        {
            rule.stars = pTerrain->getDefense(&actor);
        }
        return rule;
    }

    std::shared_ptr<const ReplyFacts> ReplyFactsBuilder::factsFor(std::int32_t actorIndex, Unit & actor,
                                                                  const TilePoint & destination)
    {
        const ActorKey key{actorIndex, destination.x, destination.y};
        if (std::shared_ptr<const ReplyFacts> cached = findActorFacts(key); cached != nullptr)
        {
            return cached;
        }
        const auto started = m_profileTimings ? Clock::now() : Clock::time_point{};
        auto facts = std::make_shared<ReplyFacts>();
        facts->tile = cachedTileFacts(destination);
        Coordinator::pumpUiEventsIfDue();
        if (!m_hasCombatModifiers && m_hasRulesCache &&
            destination.x >= 0 && destination.y >= 0 && destination.x < m_width && destination.y < m_height)
        {
            // Without COs, Terrain::getDefense equals max(0, getBaseDefense()) when actor uses terrain defense.
            TerrainDefenseRule rule;
            rule.luck = REPLY_TERRAIN_LUCK;
            rule.defensePerStar = m_ruleDefensePerStar;
            rule.hpScaled = m_ruleHpScaled;
            rule.formula = m_ruleFormula;
            if (actor.useTerrainDefense())
            {
                const std::size_t slot = static_cast<std::size_t>(destination.y) * static_cast<std::size_t>(m_width) +
                    static_cast<std::size_t>(destination.x);
                std::int16_t & cachedStars = m_tileBaseDefense[slot];
                if (cachedStars < 0)
                {
                    Terrain * pTerrain = m_map.getTerrain(destination.x, destination.y);
                    cachedStars = pTerrain != nullptr
                        ? static_cast<std::int16_t>(std::max<qint32>(0, pTerrain->getBaseDefense()))
                        : std::int16_t{0};
                }
                rule.stars = cachedStars;
            }
            facts->terrain = rule;
        }
        else
        {
            facts->terrain = projectedTerrainRule(m_map, actor, destination);
        }
        facts->actorRealHp = actor.getHp();
        const KnownUnit & actorUnit = known(actorIndex);
        const bool applyCoScale = m_hasCombatModifiers;
        const QPoint defPt(destination.x, destination.y);
        facts->shots.reserve(facts->tile->shooters.size());
        for (const ReplyShooterFacts & shooter : facts->tile->shooters)
        {
            Coordinator::pumpUiEventsIfDue();
            ReplyShotBase shot;
            const KnownUnit & enemy = known(shooter.shooterIndex);
            Unit* pEnemy = shooter.live ? liveUnitFor(m_map, enemy) : nullptr;
            if (pEnemy != nullptr)
            {
                const QPoint atkPt = !shooter.firingTiles.empty()
                    ? QPoint(shooter.firingTiles.front().x, shooter.firingTiles.front().y)
                    : QPoint(enemy.x, enemy.y);
                shot.rawBase =
                    m_oracle.baseDamageAgainst(*pEnemy, actor, shooter.distance, enemy.minRange, enemy.maxRange);
                shot.withAmmo = shot.rawBase >= 0
                                    ? shot.rawBase
                                    : m_oracle.baseDamageWithAmmo(*pEnemy, actor, shooter.distance, enemy.minRange,
                                                                  enemy.maxRange);
                if (applyCoScale)
                {
                    if (shot.rawBase > 0.0)
                    {
                        shot.rawBase = coScaledBaseDamage(
                            m_map, facts->terrain.formula, *pEnemy, atkPt, actor, defPt, shot.rawBase, false);
                        shot.withAmmo = shot.rawBase;
                    }
                    else if (shot.withAmmo > 0.0)
                    {
                        shot.withAmmo = coScaledBaseDamage(
                            m_map, facts->terrain.formula, *pEnemy, atkPt, actor, defPt, shot.withAmmo, false);
                    }
                }
                if (anyCounterTile(shooter.direct, shooter.firingTiles, destination))
                {
                    shot.counterRawBase = m_oracle.baseDamageAgainst(actor, *pEnemy, COUNTER_DISTANCE,
                                                                     actorUnit.minRange, actorUnit.maxRange);
                    if (applyCoScale && shot.counterRawBase > 0.0)
                    {
                        shot.counterRawBase = coScaledBaseDamage(
                            m_map, facts->terrain.formula, actor, defPt, *pEnemy, atkPt, shot.counterRawBase, true);
                    }
                }
            }
            facts->shots.push_back(shot);
        }
        ++m_stats.actorFacts;
        std::shared_ptr<const ReplyFacts> result = std::move(facts);
        insertActorFacts(key, result);
        if (m_profileTimings)
            m_stats.nanos += nanosSince(started);
        return result;
    }
}
