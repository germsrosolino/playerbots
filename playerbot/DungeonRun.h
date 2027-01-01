#pragma once

#include "Entities/ObjectGuid.h"
#include "playerbot/WorldPosition.h"
#include <memory>
#include <set>
#include <map>
#include <vector>
#include <string>

class Player;
class PlayerbotAI;
class Unit;
namespace ai { class Action; }

// Transient shared state, owned by participating bots; no DB writes, no change
// to group leadership, no global registry. All movement is in the group's map.
class DungeonRun
{
public:
    static bool HandleCommand(PlayerbotAI* ai, Player& requester, const std::string& text);
    static void ManualOrder(PlayerbotAI* ai, Player& requester, const std::string& text);
    static void Update(PlayerbotAI* ai);
    static bool ControlsMovement(PlayerbotAI* ai);
    static bool AllowAction(PlayerbotAI* botAI, ai::Action* action);
    static bool AllowAttack(PlayerbotAI* ai, Unit* target);
    static bool AllowPull(PlayerbotAI* ai, Unit* target);
    static bool AllowSpell(PlayerbotAI* ai, uint32 spellId, Unit* target, const ai::WorldPosition* ground = nullptr);
    static bool NeedsHealerDrink(PlayerbotAI* ai);
    static ObjectGuid AssistTarget(PlayerbotAI* ai);

private:
    enum Mode { Running, Paused, Blocked, Stopped, Complete };
    Mode mode = Running;
    ObjectGuid tank, healer, owner, pullTarget, witnessedObjective;
    uint32 mapId = 0, instanceId = 0, objectiveEntry = 0;
    unsigned manaThreshold = 80;
    std::vector<ObjectGuid> roster;
    std::vector<ai::WorldPosition> objectives; // ordered guidance destinations; not movement scripts
    std::set<ObjectGuid> ownedMovement;
    std::map<ObjectGuid, time_t> lastFollowerTry;
    std::vector<ai::WorldPosition> visited;
    time_t lastLeaderTry = 0, pullSince = 0, waitSince = 0, combatEnded = 0, lastDrinkTry = 0, lastNotice = 0;
    uint32 lastDrinkMana = 0;
    bool wasInCombat = false, objectiveKilled = false;
    std::string status = "Starting";
    unsigned routeFailures = 0;

    static std::shared_ptr<DungeonRun> Active(PlayerbotAI* ai);
    bool Contains(Player* bot) const;
    std::vector<Player*> Members(Player* bot) const;
    bool ValidRoster(Player* bot) const;
    void Status(PlayerbotAI* ai, const std::string& text);
    void StopOwned(Player* tankPlayer);
    void CancelPull(PlayerbotAI* ai);
    void Block(PlayerbotAI* ai, const std::string& reason);
    void Tick(PlayerbotAI* ai);
    void Advance(PlayerbotAI* ai, const std::vector<Player*>& members);
    void Follow(PlayerbotAI* ai, Player* leader);
    bool LoadObjective(PlayerbotAI* ai, uint32 entry);
};
