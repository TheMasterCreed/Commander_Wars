#include "ai/coordinator/capturedanger.h"

#include <algorithm>
#include <numeric>

namespace Coordinator
{
    std::optional<double> largestShot(std::span<const ShotReport> shots)
    {
        double largest = 0;
        for (const ShotReport & shot : shots)
        {
            const std::optional<double> contribution = shotContribution(shot);
            if (!contribution)
            {
                return std::nullopt;
            }
            largest = std::max(largest, *contribution);
        }
        return largest;
    }

    std::vector<std::size_t> focusedFireOrder(std::span<const double> baseDamage)
    {
        std::vector<std::size_t> order(baseDamage.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](std::size_t left, std::size_t right)
        {
            return baseDamage[left] > baseDamage[right];
        });
        return order;
    }

    namespace CaptureDangerDetail
    {
        void applyShot(double damage, double & hp, CaptureReply & reply)
        {
            const double raw = std::max(damage, 0.0);
            const double shot = engineShotDamage(raw);
            const double remaining = hp * FastBattleEstimate::HP_SCALE;
            reply.damage += std::min(raw, remaining);
            reply.applied += std::min(shot, remaining);
            hp = engineHpAfterReply(hp, shot);
        }

        void fireShot(double damage, double & hp, CaptureReply & reply, std::vector<bool> & fired,
                      std::size_t index)
        {
            fired[index] = engineShotDamage(damage) > 0;
            applyShot(damage, hp, reply);
        }

        ReplyOutcome finishReply(ReplyOutcome outcome, double hp)
        {
            outcome.hp = hp;
            outcome.hpSteps = ceilHpSteps(hp);
            outcome.reply.hpSteps = outcome.hpSteps;
            outcome.destroyed = outcome.hpSteps <= 0;
            return outcome;
        }
    }

    std::int32_t unrepliedDeliveredTurn(const CaptureWalkInput & input)
    {
        return CaptureDangerDetail::walkPoints(input, [](double &, CaptureReply &) {}).deliveredTurn;
    }

    std::int32_t deliveredTurnAfterReply(const CaptureWalkInput & input, double hpAfterReply)
    {
        const double clampedAfter = std::max(hpAfterReply, 0.0);
        const double firstTurnLoss = std::max(0.0, std::max(input.hp, 0.0) - clampedAfter);
        bool replied = false;
        return CaptureDangerDetail::walkPoints(input, [&](double & hp, CaptureReply &)
        {
            if (!replied)
            {
                hp = clampedAfter;
                replied = true;
            }
            else if (firstTurnLoss > 0.0)
            {
                hp = std::max(0.0, hp - firstTurnLoss);
            }
        }).deliveredTurn;
    }
}
