#pragma once
#include <algorithm>
#include <cstdint>

namespace DungeonRunPolicy
{
    inline constexpr unsigned DefaultMana = 80;
    inline constexpr unsigned MaxRouteFailures = 5;
    inline constexpr unsigned MaxFrontiers = 80;
    inline constexpr float StepLimit = 12.0f;
    inline constexpr float FollowDistance = 8.0f;
    inline constexpr float PartyDistance = 18.0f;
    inline constexpr float PartyBuffer = 5.0f;

    inline bool ManaReady(std::uint32_t current, std::uint32_t maximum, unsigned required)
    {
        // Zero mana must NOT be mistaken for a non-mana user.
        return maximum != 0 && std::uint64_t(current) * 100 >= std::uint64_t(maximum) * required;
    }

    inline bool ObjectiveComplete(bool configured, bool witnessedEngagement, bool observedDead,
                                  bool partyInCombat)
    {
        return configured && witnessedEngagement && observedDead && !partyInCombat;
    }

    inline bool CanAdvance(bool allPresent, bool allAlive, bool inCombat, bool gathered,
                           bool healthy, bool healerReady, bool recovering)
    {
        return allPresent && allAlive && !inCombat && gathered && healthy && healerReady && !recovering;
    }

    inline bool AllowProactiveAttack(bool active, bool engaged, bool leader, bool selected)
    {
        return !active || engaged || (leader && selected);
    }
}
