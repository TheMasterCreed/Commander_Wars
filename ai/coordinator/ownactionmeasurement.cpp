#include "ai/coordinator/ownactionmeasurement.h"

#include <cmath>
#include <limits>
#include <optional>

namespace Coordinator
{
    MeasuredCounter measuredCounter(const FireFacts & fire, std::int32_t targetHp,
                                    std::int32_t actorHp, double actorRealHp)
    {
        MeasuredCounter result{.isolatedSteps = fire.counterSteps, .hpAfter = actorRealHp};
        if (targetHp <= 0)
        {
            return result;
        }
        const auto isolatedHp = fire.targetHpSteps - std::min(fire.damageSteps, fire.targetHpSteps);
        if (isolatedHp <= 0 || targetHp > isolatedHp)
        {
            result.status = StockQuoteStatus::UnusablePlanChain;
            return result;
        }
        result.steps = std::min(fire.counterSteps, actorHp);
        if (targetHp < isolatedHp)
        {
            // FireFacts retains steps only; use the oracle's real-hp loss conversion after scaling.
            const double damage = static_cast<double>(fire.counterSteps) * targetHp * FastBattleEstimate::HP_SCALE / isolatedHp;
            result.steps = std::min(damageStepsFrom(actorRealHp, damage), actorHp);
            result.counterScaled = true;
        }
        result.hpAfter = realHpAfterAction(actorRealHp, ActionHpOutcome{
            .hpSteps = actorHp - result.steps, .realHpFromSteps = result.steps > 0,
        });
        return result;
    }

    StockQuoteStatus ownActionFacts(const PlanChainEntry & entry, double actorRealHp, bool startKnown)
    {
        if (entry.actorHpSteps == UNKNOWN_ACTION_HP || entry.actorHpSteps != ceilHpSteps(actorRealHp) || !startKnown)
        {
            return StockQuoteStatus::MissingActionFacts;
        }
        if (entry.pBundle != nullptr &&
            ((entry.pBundle->components.size() > 1 && !isTransportUnloadBundle(*entry.pBundle)) ||
             servesOtherUnit(*entry.pBundle)))
        {
            return StockQuoteStatus::UnsupportedAction;
        }
        return StockQuoteStatus::Available;
    }

    OwnActionMeasurement measureOwnActions(std::span<const PlanChainEntry> ordered,
                                           std::span<ReplyTargetFacts> targets)
    {
        OwnActionMeasurement result;
        result.ownStatus.assign(ordered.size(), StockQuoteStatus::Available);
        std::vector<bool> hasCounterResult(ordered.size(), false);
        result.counters.resize(ordered.size());
        result.chain = planChain(ordered, [&](std::size_t index, const FireFacts & fire,
                                              std::int32_t targetHp, std::int32_t actorHp)
        {
            const auto counter = measuredCounter(fire, targetHp, actorHp, targets[index].target.hp);
            result.counters[index] = counter;
            result.ownStatus[index] = counter.status;
            hasCounterResult[index] = true;
            if (counter.status != StockQuoteStatus::Available)
            {
                return ActionCounterDamage{};
            }
            targets[index].target.hp = counter.hpAfter;
            return ActionCounterDamage{counter.steps, ActionCounterSource::Repriced};
        });
        result.status = StockQuoteStatus::Available;
        result.hpAfterActions.resize(ordered.size());
        for (std::size_t index = 0; index < ordered.size(); ++index)
        {
            if (!result.chain.targetsAlive[index])
            {
                result.ownStatus[index] = StockQuoteStatus::TargetAlreadyGone;
            }
            if (result.ownStatus[index] != StockQuoteStatus::Available)
            {
                if (result.status == StockQuoteStatus::Available)
                {
                    result.status = result.ownStatus[index];
                }
                continue;
            }
            if (!hasCounterResult[index])
            {
                targets[index].target.hp = realHpAfterAction(targets[index].target.hp, result.chain.outcomes[index]);
            }
            else if (result.counters[index].counterScaled)
            {
                ++result.scaledCounterUnits;
                const auto isolatedHp = ordered[index].actorHpSteps -
                    std::min(result.counters[index].isolatedSteps, ordered[index].actorHpSteps);
                result.scaledCounterSurvivalDifferences +=
                    (result.chain.outcomes[index].hpSteps <= 0) != (isolatedHp <= 0) ? 1 : 0;
            }
            else
            {
                ++result.certainCounterUnits;
            }
            result.hpAfterActions[index] = targets[index].target.hp;
        }
        return result;
    }

    OwnActionMeasurement measureCombatOwnActions(std::span<const PlanChainEntry> ordered,
                                                 std::span<ReplyTargetFacts> targets, const OwnFireAt & fireAt)
    {
        OwnActionMeasurement result;
        result.status = StockQuoteStatus::Available;
        result.ownStatus.assign(ordered.size(), StockQuoteStatus::Available);
        result.ownShots.resize(ordered.size());
        result.counters.resize(ordered.size());
        for (std::size_t i = 0; i < ordered.size(); ++i)
        {
            const auto & entry = ordered[i];
            const auto & bundle = *entry.pBundle;
            auto & actorHp = targets[i].target.hp;
            const bool alive = targetsAliveIn(fireTargetsOf(bundle), result.chain.chain);
            result.chain.targetsAlive.push_back(alive);
            if (!alive)
            {
                result.ownStatus[i] = result.status = StockQuoteStatus::TargetAlreadyGone;
                return result;
            }
            const auto * part = bundle.components.size() == 1 ? &bundle.components.front() : nullptr;
            if (!part || part->kind != ComponentKind::Fire)
            {
                const auto outcome = hpAfterActionOn(bundle, entry.actorHpSteps, result.chain.chain);
                actorHp = realHpAfterAction(actorHp, outcome);
                result.chain.outcomes.push_back(outcome);
                result.hpAfterActions.push_back(actorHp);
                continue;
            }
            const FireFacts & fire = part->fire;
            const auto currentHealth = [&](double hp) {
                return fire.reservesTerrainHp ? std::llround(hp * TERRAIN_HP_PER_STEP) : ceilHpSteps(hp);
            };
            const double maxHp = fire.reservesTerrainHp
                ? static_cast<double>(std::numeric_limits<std::int32_t>::max()) / TERRAIN_HP_PER_STEP
                : UNIT_HP_STEPS;
            if (!std::isfinite(fire.targetRealHp) || fire.targetRealHp <= 0 || fire.targetRealHp > maxHp ||
                currentHealth(fire.targetRealHp) != fire.targetHpSteps)
            {
                result.ownStatus[i] = result.status = StockQuoteStatus::MissingActionFacts;
                return result;
            }
            auto & hp = result.targetRealAfter.try_emplace(fire.targetUnitId, fire.targetRealHp).first->second;
            auto & ammo = result.targetAmmoAfter.try_emplace(fire.targetUnitId, fire.targetAmmo).first->second;
            const bool terrainTarget = isTerrainTargetId(fire.targetUnitId);
            const bool changed = !terrainTarget && (hp != fire.targetRealHp || ammo != fire.targetAmmo);
            OwnFireReport quote = changed ? fireAt(bundle.unitId, bundle.destination, fire.targetUnitId, actorHp, hp, ammo)
                                          : fire.isolated;
            if (terrainTarget && entry.actorHpSteps > 0 && ceilHpSteps(actorHp) != entry.actorHpSteps && quote.damage > 0)
                quote.damage = quote.damage * (static_cast<double>(ceilHpSteps(actorHp)) / static_cast<double>(entry.actorHpSteps));
            if (!std::isfinite(quote.damage) || quote.damage < 0 || !std::isfinite(quote.counter))
            {
                result.ownStatus[i] = result.status = StockQuoteStatus::UnusablePlanChain;
                return result;
            }
            auto & shot = result.ownShots[i];
            shot = {fire.targetUnitId, actorHp, engineHpAfterReply(actorHp, engineShotDamage(quote.counter)), hp,
                    engineHpAfterReply(hp, engineShotDamage(quote.damage)), quote};
            if (quote.counter >= 0 && quote.counterWeapon >= 0 && quote.counterWeapon < 2 && ammo[quote.counterWeapon] > 0)
                --ammo[quote.counterWeapon];
            hp = shot.targetAfter;
            actorHp = shot.attackerAfter;
            const int actorSteps = ceilHpSteps(actorHp);
            const auto targetSteps = static_cast<std::int32_t>(currentHealth(hp));
            result.chain.chain[fire.targetUnitId] = {fire.targetHpSteps, targetSteps};
            result.chain.outcomes.push_back({.hpSteps = actorSteps, .counterApplied = quote.counter > 0,
                                             .victimIndex = fire.targetUnitId, .victimHpSteps = targetSteps});
            result.counters[i] = {.isolatedSteps = fire.counterSteps, .steps = entry.actorHpSteps - actorSteps,
                                  .counterScaled = changed, .hpAfter = actorHp};
            result.hpAfterActions.push_back(actorHp);
            if (changed)
            {
                ++result.scaledCounterUnits;
                result.scaledCounterSurvivalDifferences += (actorSteps <= 0) != (fire.counterSteps >= entry.actorHpSteps);
            }
            else
                ++result.certainCounterUnits;
        }
        return result;
    }
}
