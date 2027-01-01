#include "playerbot/playerbot.h"
#include "DungeonRun.h"
#include "DungeonRunPolicy.h"

#include "Groups/Group.h"
#include "Grids/GridNotifiers.h"
#include "Grids/GridNotifiersImpl.h"
#include "Grids/CellImpl.h"
#include "Entities/CreatureLinkingMgr.h"
#include "playerbot/ServerFacade.h"
#include "strategy/actions/DungeonPositioningSafety.h"
#include "strategy/actions/AttackAction.h"
#include "strategy/generic/PullStrategy.h"
#include "strategy/values/LastMovementValue.h"
#include "strategy/values/HazardsValue.h"
#include "strategy/values/PositionValue.h"
#include "AI/BaseAI/CreatureAI.h"
#include "strategy/values/PossibleAttackTargetsValue.h"
#include <algorithm>
#include <cmath>
#include <sstream>
#include <cctype>

#ifdef MANGOSBOT_ZERO
using namespace DungeonRunPolicy;
namespace
{
using namespace ai;
using namespace DungeonRunPolicy;
using DungeonPositioningSafety::Point;
using Path = std::vector<WorldPosition>;

bool InDungeon(Player* bot)
{
    return bot && bot->IsInWorld() && !bot->IsBeingTeleported() && bot->GetMap() &&
        bot->GetMap()->IsDungeon() && !bot->GetMap()->IsRaid() && !bot->GetMap()->IsBattleGround() &&
        bot->GetGroup() && !bot->GetGroup()->IsRaidGroup() &&
        bot->GetGroup()->GetMembersCount() >= 2 && bot->GetGroup()->GetMembersCount() <= 5;
}

bool SameInstance(Player* a, Player* b)
{
    return a && b && a->IsInWorld() && b->IsInWorld() && !b->IsBeingTeleported() && a->IsInMap(b);
}

bool DryLand(Player* bot)
{
    return !bot->GetTransport() && !bot->IsInWater() && !sServerFacade.IsUnderwater(bot);
}

bool IsPartyUnit(Player* bot, Unit* unit)
{
    if (!unit || !unit->IsAlive() || !bot->IsInMap(unit) || !bot->GetGroup())
        return false;
    if (bot->GetGroup()->IsMember(unit->GetObjectGuid()))
        return true;
    Unit* owner = unit->GetMaster();
    return owner && bot->GetGroup()->IsMember(owner->GetObjectGuid());
}

bool Engaged(Player* bot, Unit* target)
{
    if (!target || !target->IsAlive() || !bot->IsInMap(target) ||
        (!target->IsInCombat() && !target->GetVictim()))
        return false;
    if (IsPartyUnit(bot, target->GetVictim()))
        return true;
    for (HostileReference* ref : target->getThreatManager().getThreatList())
        if (ref && IsPartyUnit(bot, ref->getTarget()))
            return true;
    return false;
}

bool Attackable(Player* bot, Unit* u)
{
    return u && u->IsCreature() && u->IsAlive() && bot->IsInMap(u) && bot->CanAttack(u) &&
        u->CanAttack(bot) && (u->CanAttackOnSight(bot) || sServerFacade.IsHostileTo(u, bot));
}

bool Pullable(Player* bot, Unit* u)
{
    return Attackable(bot, u) && u->CanAttackOnSight(bot) &&
        PossibleAttackTargetsValue::IsPossibleTarget(u, bot, bot->GetMap()->GetVisibilityDistance(), false) &&
        !PossibleAttackTargetsValue::HasBreakableCC(u, bot) &&
        !PossibleAttackTargetsValue::HasUnBreakableCC(u, bot);
}

std::vector<Unit*> Scan(Player* bot)
{
    std::list<Unit*> units;
    const float range = bot->GetMap()->GetVisibilityDistance();
    MaNGOS::AnyUnitInObjectRangeCheck check(bot, range);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(units, check);
    Cell::VisitAllObjects(bot, searcher, range);
    return {units.begin(), units.end()};
}

Point Pt(const WorldPosition& p) { return {p.getX(), p.getY(), p.getZ()}; }

// A bounded, exact navmesh prefix; no off-mesh or incomplete-path fallbacks.
// Do not overwrite the existing Phase 1 pathfinder helper.
Path Prefix(Player* bot, const WorldPosition& dest)
{
    WorldPosition start(bot);
    if (!dest.isValid() || start.getMapId() != dest.getMapId()) return {};
    Path raw = dest.getPathStepFrom(start, bot, true);
    if (raw.size() < 2) return {};
    Path path{start};
    float remaining = StepLimit;
    for (const WorldPosition& next : raw)
    {
        if (!next.isValid() || next.getMapId() != start.getMapId()) return {};
        WorldPosition prev = path.back();
        float len = prev.distance(next);
        if (len < 0.01f) continue;
        float step = std::min(remaining, len);
        Point p = DungeonPositioningSafety::Along(Pt(prev), Pt(next), step / len);
        path.emplace_back(start.getMapId(), p.x, p.y, p.z);
        remaining -= step;
        if (remaining < 0.01f) break;
    }
    // Require a real collision/LOS-clear segment sequence, including local
    // dynamic door obstruction. Do not jump from start to an endpoint.
    const float height = bot->GetCollisionHeight();
    for (size_t i = 1; i < path.size(); ++i)
        if (!bot->GetMap()->IsInLineOfSight(path[i-1].getX(), path[i-1].getY(), path[i-1].getZ()+height,
            path[i].getX(), path[i].getY(), path[i].getZ()+height, true))
            return {};
    return path.size() >= 2 ? path : Path{};
}

bool DirectLink(Creature* slave, Creature* master)
{
    if (slave == master) return true;
    auto* info = sCreatureLinkingMgr.GetLinkedTriggerInformation(slave);
    if (!info || !(info->linkingFlag & (FLAG_AGGRO_ON_AGGRO | FLAG_TO_AGGRO_ON_AGGRO)))
        return false;
    if (info->masterDBGuid && info->masterDBGuid != master->GetDbGuid()) return false;
    if (!info->masterDBGuid && info->masterId != master->GetEntry()) return false;
    return !info->searchRange || slave->GetDistance(master) <= info->searchRange;
}

bool SamePack(Unit* a, Unit* b)
{
    if (!a || !b) return false;
    if (a == b) return true;
    if (!a->IsCreature() || !b->IsCreature()) return false;
    auto* x = static_cast<Creature*>(a);
    auto* y = static_cast<Creature*>(b);
    return (x->GetCreatureGroup() && x->GetCreatureGroup() == y->GetCreatureGroup()) ||
        DirectLink(x, y) || DirectLink(y, x);
}

// Scan actual idle hostiles, not only "possible attack targets" (which excludes
// many unengaged mobs). Include the worst follower's aggro radius + clearance.
float DangerRadius(Unit* u, const std::vector<Player*>& party, float buffer)
{
    float radius = 0.0f;
    for (Player* p : party)
        radius = std::max(radius, u->GetAttackDistance(p) + p->GetObjectBoundingRadius());
    return radius + u->GetObjectBoundingRadius() + buffer;
}

Unit* FirstDanger(Player* bot, const Path& path, const std::vector<Unit*>& units,
                  const std::vector<Player*>& party, Unit* allowedPack, float buffer)
{
    for (size_t i = 1; i < path.size(); ++i)
    {
        Unit* first = nullptr;
        float nearest = 1e9f;
        for (Unit* u : units)
        {
            if (!Attackable(bot, u) || Engaged(bot, u) || SamePack(u, allowedPack)) continue;
            float radius = DangerRadius(u, party, buffer);
            if (!u->CanAttackOnSight(bot) || radius <= buffer) continue;
            const Point center = Pt(WorldPosition(u));
            bool escaping = false; // never plan a new route INTO an idle pack
            auto visible = [bot, u](Point p)
            {
                return u->IsWithinLOS(p.x, p.y, p.z + bot->GetCollisionHeight(), true);
            };
            if (!DungeonPositioningSafety::SegmentUnsafe(Pt(path[i-1]), Pt(path[i]), center,
                radius, escaping, visible))
                continue;
            const float d = path[i-1].distance(WorldPosition(u));
            if (d < nearest) { first = u; nearest = d; }
        }
        if (first) return first;
    }
    return nullptr;
}

bool HazardFree(PlayerbotAI* ai, const Path& path)
{
    // The same stored hazard representation used by Phase 1.
    auto hazards = ai->GetAiObjectContext()->GetValue<std::list<ai::HazardPosition>>("hazards")->Get();
    for (const auto& hazard : hazards)
    {
        if (hazard.first.getMapId() != ai->GetBot()->GetMapId()) continue;
        bool escaping = false;
        for (size_t i = 1; i < path.size(); ++i)
            if (DungeonPositioningSafety::SegmentUnsafe(Pt(path[i-1]), Pt(path[i]),
                Pt(hazard.first), hazard.second + 1.0f, escaping, [](Point){ return true; }))
                return false;
    }
    return true;
}

bool Dispatch(PlayerbotAI* ai, const Path& path)
{
    Player* bot = ai->GetBot();
    if (path.size() < 2 || !ai->CanMove() || !DryLand(bot) || !bot->IsAlive() ||
        bot->IsNonMeleeSpellCasted(true, false, true) || !bot->IsStandState() ||
        WorldPosition(bot).distance(path.front()) > 0.5f || !HazardFree(ai, path))
        return false;
    auto& last = ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
    last.lastPath.clear();
    last.lastMoveShort = WorldPosition();
    last.lastFollow = nullptr;
    last.lastFlee = 0;
    last.lastFleeTo = WorldPosition();
    last.nextTeleport = 0;
    last.moveEvent = Event("dungeon run");
    auto& mm = *bot->GetMotionMaster();
    mm.Clear(false, true);
    auto points = WorldPosition().toPointsArray(path);
    mm.MovePath(points, FORCED_MOVEMENT_RUN, false, false);
    return true;
}

bool IsBot(Player* player)
{
    return player && player->GetPlayerbotAI() && !player->GetPlayerbotAI()->IsRealPlayer();
}

void Reply(PlayerbotAI* ai, Player* requester, const std::string& status)
{
    if (requester)
        ai->TellPlayerNoFacing(requester, "Dungeon run: " + status,
            PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, true, false, true);
}

std::string Lower(std::string s)
{
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool ParsePercent(const std::string& text, unsigned& value)
{
    if (text.empty() || text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos)
        return false;
    unsigned parsed = static_cast<unsigned>(std::stoi(text));
    if (parsed < 5 || parsed > 100) return false;
    value = parsed;
    return true;
}
}

std::shared_ptr<DungeonRun> DungeonRun::Active(PlayerbotAI* ai)
{
    auto run = ai->GetDungeonRun();
    return run && run->Contains(ai->GetBot()) && run->mode != Stopped
        ? run : nullptr;
}

bool DungeonRun::Contains(Player* bot) const
{
    return InDungeon(bot) && bot->GetMapId() == mapId && bot->GetInstanceId() == instanceId &&
        std::find(roster.begin(), roster.end(), bot->GetObjectGuid()) != roster.end() &&
        bot->GetGroup()->IsMember(tank) && bot->GetGroup()->IsMember(owner);
}

std::vector<Player*> DungeonRun::Members(Player* bot) const
{
    std::vector<Player*> result;
    for (const ObjectGuid& guid : roster)
    {
        Player* p = sObjectMgr.GetPlayer(guid);
        if (SameInstance(bot, p) && p->GetGroup() == bot->GetGroup()) result.push_back(p);
    }
    return result;
}

bool DungeonRun::ValidRoster(Player* bot) const
{
    if (!Contains(bot) || bot->GetGroup()->GetMembersCount() != roster.size()) return false;
    for (const auto& slot : bot->GetGroup()->GetMemberSlots())
        if (std::find(roster.begin(), roster.end(), slot.guid) == roster.end()) return false;
    return true;
}

void DungeonRun::Status(PlayerbotAI* ai, const std::string& text)
{
    if (text == status) return;
    status = text;
    time_t now = time(nullptr);
    if (mode != Running || now - lastNotice >= 5)
    {
        lastNotice = now;
        Reply(ai, sObjectMgr.GetPlayer(owner), status);
    }
}

void DungeonRun::StopOwned(Player* tankPlayer)
{
    for (Player* p : Members(tankPlayer))
        if (IsBot(p) && ownedMovement.count(p->GetObjectGuid()))
        {
            auto* memberAI = p->GetPlayerbotAI();
            const auto& last = memberAI->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
            if (last.moveEvent.getSource() == "dungeon run" && !p->IsNonMeleeSpellCasted(true, false, true))
                memberAI->StopMoving();
        }
    ownedMovement.clear();
}

void DungeonRun::Block(PlayerbotAI* ai, const std::string& reason)
{
    mode = Blocked;
    CancelPull(ai);
    StopOwned(ai->GetBot());
    Status(ai, "Needs route guidance: " + reason + ". Paused; use resume after resolving.");
}

void DungeonRun::CancelPull(PlayerbotAI* ai)
{
    // Only cancel the reservation created by this run. Do not terminate a
    // manual pull or launch a pet at an unengaged target on cancellation.
    Player* leader = sObjectMgr.GetPlayer(tank);
    if (pullTarget && SameInstance(ai->GetBot(), leader) && IsBot(leader))
    {
        auto* leaderAI = leader->GetPlayerbotAI();
        if (auto* pull = PullStrategy::Get(leaderAI); pull && pull->HasTarget() &&
            pull->GetTarget()->GetObjectGuid() == pullTarget)
        {
            if (!pull->IsPullPendingToStart())
                if (Pet* pet = leader->GetPet())
                    if (auto* petAI = static_cast<Creature*>(pet)->AI())
                        petAI->SetReactState(pull->GetPetReactState());
            pull->OnPullEnded();
            auto& positions = leaderAI->GetAiObjectContext()->GetValue<PositionMap&>("position")->Get();
            positions.erase("pull");
        }
    }
    pullTarget = ObjectGuid();
    pullSince = 0;
}

bool DungeonRun::LoadObjective(PlayerbotAI* ai, uint32 entry)
{
    // Resolve a spawn from the actual installed world data. No coordinates in
    // code. The initial objective list is a route-hint extension point.
    WorldPosition best;
    float nearest = 1e9f;
    auto worker = [&](CreatureDataPair const& pair)
    {
        const auto& d = pair.second;
        if (d.mapid != mapId || d.id != entry) return false;
        WorldPosition pos(d.mapid, d.posX, d.posY, d.posZ, d.orientation);
        float dist = pos.distance(WorldPosition(ai->GetBot()));
        if (pos.isValid() && dist < nearest) { nearest = dist; best = pos; }
        return false;
    };
    sObjectMgr.DoCreatureData(worker);
    if (nearest >= 1e9f) return false;
    objectives = { best };
    objectiveEntry = entry;
    objectiveKilled = false;
    witnessedObjective = ObjectGuid();
    return true;
}

bool DungeonRun::HandleCommand(PlayerbotAI* ai, Player& requester, const std::string& text)
{
    if (text != "dungeon run" && text.compare(0, 12, "dungeon run ") != 0) return false;
    Player* bot = ai->GetBot();
    std::istringstream in(text.substr(11));
    std::string verb, arg, value, extra;
    in >> verb >> arg >> value >> extra;
    auto run = ai->GetDungeonRun();
    if (verb == "start")
    {
        unsigned mana = DefaultMana;
        if (arg.empty() || (!value.empty() && !ParsePercent(value, mana)) || !extra.empty())
        { Reply(ai, &requester, "Use start <healer name> <5-100 mana percent>."); return true; }
        if (!InDungeon(bot) || !SameInstance(bot, &requester) ||
            requester.GetGroup() != bot->GetGroup() || IsBot(&requester) || !PlayerbotAI::IsTank(bot))
        { Reply(ai, &requester, "Start requires a real party member and a tank bot in the same ordinary 2-5 player dungeon."); return true; }
        if (run && run->mode != Stopped && run->mode != Complete)
        { Reply(ai, &requester, "Already configured; use resume, status or stop."); return true; }
        auto next = std::make_shared<DungeonRun>();
        next->tank = bot->GetObjectGuid();
        next->owner = requester.GetObjectGuid();
        next->mapId = bot->GetMapId();
        next->instanceId = bot->GetInstanceId();
        next->manaThreshold = mana;
        for (auto const& slot : bot->GetGroup()->GetMemberSlots())
        {
            Player* p = sObjectMgr.GetPlayer(slot.guid);
            if (!SameInstance(bot, p) || !DryLand(p) || p->GetGroup() != bot->GetGroup())
            { Reply(ai, &requester, "Everyone must be present on dry land in this instance."); return true; }
            if (IsBot(p))
            {
                auto assigned = p->GetPlayerbotAI()->GetDungeonRun();
                if (assigned && assigned->mode != Stopped && assigned->mode != Complete)
                { Reply(ai, &requester, "A party bot already belongs to a dungeon run."); return true; }
                if (!p->GetPlayerbotAI()->GetSecurity()->CheckLevelFor(
                    PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, true, &requester))
                { Reply(ai, &requester, "You cannot command every party bot."); return true; }
                if (Pet* pet = p->GetPet())
                    if (auto* petAI = static_cast<Creature*>(pet)->AI(); petAI && petAI->GetReactState() == REACT_AGGRESSIVE)
                    { Reply(ai, &requester, "Set bot pets to defensive/passive before starting a run."); return true; }
                if (p != bot && Lower(p->GetName()) == Lower(arg) && PlayerbotAI::IsHeal(p) &&
                    p->GetMaxPower(POWER_MANA))
                    next->healer = p->GetObjectGuid();
            }
            next->roster.push_back(slot.guid);
        }
        if (!next->healer)
        { Reply(ai, &requester, "Named healer must be a different healing-strategy bot with mana."); return true; }
        // Limited, explicit final-objective hints for initial validation.
        // Resolve against actual creature spawns; all other maps may explore,
        // but cannot report completion without a configured objective.
        if (next->mapId == 129) next->LoadObjective(ai, 7358); // Razorfen Downs: Amnennar
        if (next->mapId == 389) next->LoadObjective(ai, 11519); // Ragefire Chasm: Bazzalan
        for (Player* p : next->Members(bot))
            if (IsBot(p))
            {
                p->GetPlayerbotAI()->SetDungeonRun(next);
                if (!p->IsInCombat()) p->GetPlayerbotAI()->StopMoving();
            }
        Reply(ai, &requester, "Started. Healer mana " + std::to_string(mana) + "%; " +
            (next->objectiveEntry ? "boss objective configured." : "route discovery; no completion objective configured."));
        return true;
    }
    if (run && (bot->GetMapId() != run->mapId || bot->GetInstanceId() != run->instanceId))
    { ai->SetDungeonRun(nullptr); Reply(ai, &requester, "Stopped: tank left the instance."); return true; }
    if (!run || run->tank != bot->GetObjectGuid() || run->owner != requester.GetObjectGuid())
    { Reply(ai, &requester, "No run controlled by you on this tank. Start first."); return true; }
    if (verb == "status")
        Reply(ai, &requester, run->status + " (healer threshold " + std::to_string(run->manaThreshold) + "%)");
    else if (verb == "stop")
    {
        run->CancelPull(ai); run->StopOwned(bot); run->mode = Stopped;
        run->Status(ai, "Stopped. Normal bot orders restored.");
    }
    else if (verb == "pause" && run->mode != Stopped && run->mode != Complete)
    {
        run->CancelPull(ai); run->StopOwned(bot); run->mode = Paused;
        run->Status(ai, "Paused by controller. Manual orders available.");
    }
    else if (verb == "resume" && (run->mode == Paused || run->mode == Blocked))
    {
        if (!run->ValidRoster(bot) || !SameInstance(bot, sObjectMgr.GetPlayer(run->tank))) Reply(ai, &requester, "Party/instance changed; stop and start a new run.");
        else
        {
            run->mode = Running; run->routeFailures = 0; run->waitSince = 0;
            run->visited.clear(); run->pullTarget = ObjectGuid(); run->pullSince = 0;
            run->Status(ai, "Resumed.");
        }
    }
    else if (verb == "mana" && ParsePercent(arg, run->manaThreshold) && value.empty())
        Reply(ai, &requester, "Healer mana threshold set to " + std::to_string(run->manaThreshold) + "%.");
    else if (verb == "goal" && (run->mode == Running || run->mode == Paused || run->mode == Blocked))
    {
        // Optional manual extension point, not a mandatory waypoint recording workflow.
        uint32 entry = 0;
        if (arg.empty())
        {
            Unit* target = ai->GetUnit(requester.GetSelectionGuid());
            if (target && target->IsCreature() && bot->IsInMap(target)) entry = target->GetEntry();
        }
        else if (arg.size() <= 8 && arg.find_first_not_of("0123456789") == std::string::npos)
            entry = static_cast<uint32>(std::stoul(arg));
        if (!entry || !run->LoadObjective(ai, entry))
            Reply(ai, &requester, "Select a boss or use goal <entry> with a valid spawn in this instance.");
        else Reply(ai, &requester, "Objective configured. Resume if paused; completion requires witnessing its defeat.");
    }
    else Reply(ai, &requester, "Commands: start <healer> <mana>, pause, resume, stop, status, mana <percent>, goal [creature entry].");
    return true;
}

void DungeonRun::ManualOrder(PlayerbotAI* ai, Player& requester, const std::string& text)
{
    auto run = Active(ai);
    if (!run || run->owner != requester.GetObjectGuid() || run->mode == Paused) return;
    std::string cmd = text.substr(0, text.find(' '));
    if (cmd == "follow" || cmd == "stay" || cmd == "guard" || cmd == "attack" || cmd == "pull" ||
        cmd == "tank" || cmd == "reset" || cmd == "co" || cmd == "nc" || cmd == "all" ||
        cmd == "do" || cmd == "d" || cmd == "move" || cmd == "follow target" || cmd == "wait" ||
        cmd == "flee" || cmd == "runaway" || cmd == "pet")
    {
        if (text == "pull capability" || text == "pull readiness" || text == "co ?" || text == "nc ?") return;
        run->CancelPull(ai); run->StopOwned(ai->GetBot()); run->mode = Paused;
        run->Status(ai, "Paused for a manual order. Resume explicitly to continue.");
    }
}

bool DungeonRun::ControlsMovement(PlayerbotAI* ai)
{
    auto run = Active(ai);
    return run && (run->mode == Running || run->mode == Blocked || run->mode == Complete);
}

bool DungeonRun::AllowAction(PlayerbotAI* ai, ai::Action* action)
{
    auto run = Active(ai);
    if (!run || !action) return true;
    const auto& name = action->getName();
    if (name == "attack anything" || name == "attack tagged" || name == "attack enemy player")
        return false;
    if (run->mode == Paused) return true;
    if (name == "follow" || name == "wander" || name == "move to travel target" || name == "move to rpg target")
        return false;
    // Preserve all ordinary combat/reaction movement (except master follow).
    if (ai->GetBot()->IsInCombat() || ai->GetState() == BotState::BOT_STATE_DEAD ||
        dynamic_cast<AttackAction*>(action))
        return true; // AttackAction itself must still pass AllowAttack.
    // Autonomous NC locomotion goes through the verified corridor planner,
    // not the roaming/follow/grind movement engines. Buffs/heals/food can act.
    return !action->IsMovement() || name == "stop follow";
}

bool DungeonRun::AllowAttack(PlayerbotAI* ai, Unit* target)
{
    auto run = Active(ai);
    if (!run || run->mode == Paused) return true;
    if (!target) return false;
    return Engaged(ai->GetBot(), target) &&
        !PossibleAttackTargetsValue::HasBreakableCC(target, ai->GetBot());
}

bool DungeonRun::AllowPull(PlayerbotAI* ai, Unit* target)
{
    auto run = Active(ai);
    if (!run || run->mode == Paused) return true;
    if (!target || PossibleAttackTargetsValue::HasBreakableCC(target, ai->GetBot())) return false;
    return AllowProactiveAttack(true, Engaged(ai->GetBot(), target),
        ai->GetBot()->GetObjectGuid() == run->tank,
        run->mode == Running && target->GetObjectGuid() == run->pullTarget);
}

bool DungeonRun::AllowSpell(PlayerbotAI* ai, uint32 spellId, Unit* target, const WorldPosition* ground)
{
    auto run = Active(ai);
    if (!run || run->mode == Paused) return true;
    Player* bot = ai->GetBot();
    if (target && target != bot && bot->CanAttack(target) &&
        PossibleAttackTargetsValue::HasBreakableCC(target, bot)) return false;
    if (target && target != bot && bot->CanAttack(target) && !AllowAttack(ai, target))
    {
        auto* pull = PullStrategy::Get(ai);
        if (!pull || !pull->HasTarget() || pull->GetTarget() != target || !AllowPull(ai, target))
            return false;
    }
    const SpellEntry* spell = sServerFacade.LookupSpellInfo(spellId);
    if (!spell || IsPositiveSpell(spell)) return true;
    if (!ground && !IsAreaOfEffectSpell(spell)) return true;
    if (!bot->IsInCombat()) return false;
    float radius = 8.0f;
    for (unsigned i = 0; i < 3; ++i)
        radius = std::max(radius, GetSpellRadius(sSpellRadiusStore.LookupEntry(spell->EffectRadiusIndex[i])));
    // Unknown-effect fallback and clearance for chain/splash attacks.
    radius = std::max(radius + 2.0f, 12.0f);
    const WorldPosition caster(bot);
    const WorldPosition focus = ground ? *ground : WorldPosition(target ? target : bot);
    if (caster.distance(focus) + radius > bot->GetMap()->GetVisibilityDistance()) return false;
    for (Unit* u : Scan(bot))
    {
        if (!Attackable(bot, u)) continue;
        WorldPosition pos(u);
        if (pos.distance(caster) > radius && pos.distance(focus) > radius) continue;
        if (!Engaged(bot, u) || PossibleAttackTargetsValue::HasBreakableCC(u, bot)) return false;
    }
    return true;
}

bool DungeonRun::NeedsHealerDrink(PlayerbotAI* ai)
{
    auto run = Active(ai);
    Player* bot = ai->GetBot();
    return run && run->mode == Running && bot->GetObjectGuid() == run->healer &&
        !bot->IsInCombat() && !ManaReady(bot->GetPower(POWER_MANA), bot->GetMaxPower(POWER_MANA),
            run->manaThreshold);
}

ObjectGuid DungeonRun::AssistTarget(PlayerbotAI* ai)
{
    auto run = Active(ai);
    if (!run || run->mode == Paused || ai->GetBot()->GetObjectGuid() == run->tank) return {};
    Player* leader = sObjectMgr.GetPlayer(run->tank);
    Unit* target = SameInstance(ai->GetBot(), leader) ? leader->GetVictim() : nullptr;
    if (!target || !Engaged(ai->GetBot(), target) ||
        !PossibleAttackTargetsValue::IsValid(target, ai->GetBot())) return {};
    return target->GetObjectGuid();
}

void DungeonRun::Update(PlayerbotAI* ai)
{
    auto run = ai->GetDungeonRun();
    if (!run) return;
    Player* bot = ai->GetBot();
    // Instance changes can move a bot to another map update thread. Only
    // read immutable scope IDs there; release its own reference, not shared
    // state belonging to the original map thread.
    if (bot->GetMapId() != run->mapId || bot->GetInstanceId() != run->instanceId)
    { ai->SetDungeonRun(nullptr); return; }
    if (run->mode == Stopped) return;
    if (!run->ValidRoster(bot) || !SameInstance(bot, sObjectMgr.GetPlayer(run->tank)))
    {
        run->mode = Stopped;
        run->CancelPull(ai);
        run->StopOwned(bot);
        run->Status(ai, "Stopped: party roster or instance changed.");
        return;
    }
    if (run->mode != Running) return;
    if (Pet* pet = bot->GetPet())
        if (auto* petAI = static_cast<Creature*>(pet)->AI(); petAI && petAI->GetReactState() == REACT_AGGRESSIVE)
        { run->Block(ai, "bot pet became aggressive; set defensive/passive"); return; }
    if (bot->GetObjectGuid() == run->tank)
        run->Tick(ai);
    else
        run->Follow(ai, sObjectMgr.GetPlayer(run->tank));
}

void DungeonRun::Follow(PlayerbotAI* ai, Player* leader)
{
    Player* bot = ai->GetBot();
    if (!SameInstance(bot, leader) || !leader->IsAlive() || !bot->IsAlive() ||
        bot->IsInCombat() || leader->IsInCombat() || !DryLand(bot))
    {
        if (ownedMovement.erase(bot->GetObjectGuid()) && bot->IsAlive() && !bot->IsInCombat()) ai->StopMoving();
        return;
    }
    if (NeedsHealerDrink(ai))
    {
        if (ownedMovement.erase(bot->GetObjectGuid())) ai->StopMoving();
        return;
    }
    if (WorldPosition(bot).distance(WorldPosition(leader)) <= FollowDistance ||
        !bot->IsStopped() ||
        bot->IsNonMeleeSpellCasted(true, false, true) || !ai->CanMove()) return;
    time_t now = time(nullptr);
    if (lastFollowerTry[bot->GetObjectGuid()] == now) return;
    lastFollowerTry[bot->GetObjectGuid()] = now;
    auto path = Prefix(bot, WorldPosition(leader));
    auto units = Scan(bot);
    // Reuse only already-safe path prefixes; stop before a reserved pack.
    while (path.size() > 1 && FirstDanger(bot, path, units, {bot}, nullptr, 2.0f))
        path.pop_back();
    if (path.size() >= 2 && WorldPosition(bot).distance(path.back()) >= 1.0f)
    {
        if (!bot->IsStandState()) bot->SetStandState(UNIT_STAND_STATE_STAND);
        if (Dispatch(ai, path)) ownedMovement.insert(bot->GetObjectGuid());
    }
}

void DungeonRun::Tick(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    time_t now = time(nullptr);
    if (lastLeaderTry == now) return;
    lastLeaderTry = now;
    auto party = Members(bot);
    if (party.size() != roster.size())
    {
        StopOwned(bot); Status(ai, "Waiting for all party members to enter this instance.");
        if (!waitSince) waitSince = now;
        else if (now - waitSince > 60) Block(ai, "party member absent from this instance");
        return;
    }
    bool combat = false;
    for (Player* p : party)
        combat |= p->IsInCombat();
    // Witness actual engagement and subsequent death of a configured objective.
    // A vanished/unloaded boss or absence of nearby targets is never completion.
    if (objectiveEntry)
    {
        if (witnessedObjective)
        {
            Unit* u = ai->GetUnit(witnessedObjective);
            if (u && !u->IsAlive()) objectiveKilled = true;
        }
        if (combat && !objectiveKilled)
            for (Unit* u : Scan(bot))
                if (u && u->IsCreature() && u->GetEntry() == objectiveEntry && Engaged(bot, u))
                    witnessedObjective = u->GetObjectGuid();
    }
    if (combat)
    {
        if (!wasInCombat) { StopOwned(bot); pullTarget = ObjectGuid(); }
        wasInCombat = true; waitSince = 0; routeFailures = 0;
        Status(ai, "In combat. Resolving the current pack.");
        return;
    }
    if (wasInCombat)
    {
        wasInCombat = false; combatEnded = now; pullTarget = ObjectGuid();
    }
    if (ObjectiveComplete(objectiveEntry != 0, bool(witnessedObjective), objectiveKilled, combat))
    {
        StopOwned(bot); mode = Complete;
        Status(ai, "Complete: configured boss defeated. Holding position; use stop to restore normal orders.");
        return;
    }
    Player* h = sObjectMgr.GetPlayer(healer);
    if (!h || !PlayerbotAI::IsTank(bot) || !PlayerbotAI::IsHeal(h) || !DryLand(bot))
    { Block(ai, "tank/healer role or dry-land scope changed"); return; }
    for (Player* p : party)
        if (!p->IsAlive())
        {
            StopOwned(bot);
            Status(ai, "Waiting for resurrection: " + std::string(p->GetName()));
            if (!waitSince) waitSince = now;
            else if (now - waitSince > 60) Block(ai, "resurrection not completed; check corpse, range, and available resurrection");
            return;
        }
    // Do not pull while bots heal, drink, or catch up. A warlock's mana is
    // deliberately not the healer's readiness criterion.
    for (Player* p : party)
        if (!DryLand(p) || WorldPosition(bot).distance(WorldPosition(p)) > PartyDistance ||
            (p != bot && p->GetHealthPercent() < 70.0f) || bot->GetHealthPercent() < 90.0f)
        {
            if (ownedMovement.erase(bot->GetObjectGuid())) ai->StopMoving();
            if (!waitSince) waitSince = now;
            else if (now - waitSince > 60) { Block(ai, "party cannot gather or recover"); return; }
            Status(ai, "Waiting for party health and proximity."); return;
        }
    if (!bot->IsWithinLOSInMap(h))
    {
        if (ownedMovement.erase(bot->GetObjectGuid())) ai->StopMoving();
        if (!waitSince) waitSince = now;
        else if (now - waitSince > 60) { Block(ai, "healer cannot safely reach tank line of sight"); return; }
        Status(ai, "Waiting for healer line of sight."); return;
    }
    if (!ManaReady(h->GetPower(POWER_MANA), h->GetMaxPower(POWER_MANA), manaThreshold) ||
        h->IsNonMeleeSpellCasted(true, false, true))
    {
        if (ownedMovement.erase(bot->GetObjectGuid())) ai->StopMoving();
        Status(ai, "Waiting for healer mana (" + std::to_string(manaThreshold) + "% required).");
        // Existing drink trigger stops below 65%; explicitly request drinking
        // until configured threshold. No conjured/free resources.
        const auto currentMana = h->GetPower(POWER_MANA);
        const bool ongoingRecovery = h->IsSitState() && currentMana > lastDrinkMana;
        if (ongoingRecovery) lastDrinkTry = now;
        lastDrinkMana = currentMana;
        if (IsBot(h) && h->IsStopped() && !h->IsNonMeleeSpellCasted(true, false, true) &&
            now - lastDrinkTry >= 8)
        {
            lastDrinkTry = now;
            h->GetPlayerbotAI()->DoSpecificAction("drink", Event("dungeon run"), true);
        }
        if (!waitSince) waitSince = now;
        else if (now - waitSince > 120) Block(ai, "healer cannot recover mana; check water and combat/healing state");
        return;
    }
    waitSince = 0;
    if (now - combatEnded < 2 || !bot->IsStopped() ||
        bot->IsNonMeleeSpellCasted(true, false, true) || !ai->CanMove()) return;
    if (pullTarget && pullSince && now - pullSince > 20)
    {
        Block(ai, "pull did not engage"); return;
    }
    if (!bot->IsStandState()) bot->SetStandState(UNIT_STAND_STATE_STAND);
    Advance(ai, party);
}

void DungeonRun::Advance(PlayerbotAI* ai, const std::vector<Player*>& party)
{
    Player* bot = ai->GetBot();
    const auto units = Scan(bot);
    WorldPosition start(bot);
    Unit* chosen = pullTarget ? ai->GetUnit(pullTarget) : nullptr;
    if (chosen && (!Pullable(bot, chosen) || Engaged(bot, chosen)))
    { pullTarget = ObjectGuid(); chosen = nullptr; }
    Path route;
    if (visited.size() >= MaxFrontiers) { Block(ai, "bounded route discovery exhausted"); return; }
    if (!chosen)
    {
        // Prefer an actual configured objective's path. Otherwise choose
        // a local reachable pack, then bounded novel frontier steps.
        if (!objectives.empty())
            route = Prefix(bot, objectives.front());
        if (!route.empty())
        {
            if (start.distance(route.back()) < 1.0f) route.clear();
            else for (const auto& v : visited) if (v.distance(route.back()) < 3.0f) { route.clear(); break; }
        }
        if (!route.empty())
            chosen = FirstDanger(bot, route, units, party, nullptr, PartyBuffer);
        if (chosen && !Pullable(bot, chosen))
        { Block(ai, "an obstructing pack is not safely pullable"); return; }
        if (!chosen && route.empty())
        {
            std::vector<Unit*> candidates;
            for (Unit* u : units)
                if (Pullable(bot, u) && !Engaged(bot, u)) candidates.push_back(u);
            std::sort(candidates.begin(), candidates.end(), [&](Unit* a, Unit* b)
            {
                if (!objectives.empty())
                {
                    float sa = start.distance(WorldPosition(a)) + 0.5f * objectives.front().distance(WorldPosition(a));
                    float sb = start.distance(WorldPosition(b)) + 0.5f * objectives.front().distance(WorldPosition(b));
                    return sa < sb;
                }
                return start.distance(WorldPosition(a)) < start.distance(WorldPosition(b));
            });
            // Bound pathfinder calls independent of dungeon population.
            for (size_t i = 0; i < std::min<size_t>(candidates.size(), 4); ++i)
            {
                Path p = Prefix(bot, WorldPosition(candidates[i]));
                if (p.empty()) continue;
                Unit* blocker = FirstDanger(bot, p, units, party, candidates[i], PartyBuffer);
                if (blocker && !Pullable(bot, blocker)) continue;
                chosen = blocker ? blocker : candidates[i];
                break;
            }
        }
        if (!chosen && route.empty() && visited.size() < MaxFrontiers)
        {
            // Reusable frontier exploration around corners. Prefer new,
            // connected endpoints; an objective biases, never dictates, hops.
            for (unsigned i = 0; i < 4; ++i)
            {
                const float angle = bot->GetOrientation() + (i + routeFailures * 4) * 0.7853982f;
                WorldPosition dest(mapId, start.getX() + 18.0f * std::cos(angle),
                    start.getY() + 18.0f * std::sin(angle), start.getZ());
                Path p = Prefix(bot, dest);
                if (p.empty() || start.distance(p.back()) < 5.0f) continue;
                bool seen = false;
                for (auto const& v : visited) if (v.distance(p.back()) < 6.0f) { seen = true; break; }
                if (seen || !HazardFree(ai, p)) continue;
                Unit* blocker = FirstDanger(bot, p, units, party, nullptr, PartyBuffer);
                if (blocker)
                {
                    if (Pullable(bot, blocker)) { chosen = blocker; break; }
                    continue;
                }
                route = std::move(p); break;
            }
        }
    }
    if (chosen)
    {
        // Hold the same pull reservation until engagement/timeout; followers
        // do not advance into the pull corridor as the tank approaches.
        if (pullTarget != chosen->GetObjectGuid())
        {
            pullTarget = chosen->GetObjectGuid(); pullSince = time(nullptr);
            StopOwned(bot);
        }
        Status(ai, "Pulling " + std::string(chosen->GetName()) + ".");
        // Existing class-appropriate pull, only when in range and LOS so its
        // reach action cannot choose an unchecked long approach.
        if (PullStrategy* pull = PullStrategy::Get(ai))
        {
            if (pull->HasTarget()) return;
            if (bot->IsWithinLOSInMap(chosen) && chosen->GetDistance(bot) <= pull->GetRange() &&
                pull->CanDoPullAction(chosen))
            {
                ai->DoSpecificAction("pull my target", Event("attack anything", chosen->GetObjectGuid()), true);
                return;
            }
        }
        // Body-pull fallback along a checked path; ONLY this pack is exempt.
        Path approach = Prefix(bot, WorldPosition(chosen));
        Unit* blocker = FirstDanger(bot, approach, units, party, chosen, PartyBuffer);
        if (blocker && Pullable(bot, blocker))
        {
            if (++routeFailures >= MaxRouteFailures) { Block(ai, "multiple overlapping pack approaches"); return; }
            pullTarget = blocker->GetObjectGuid(); pullSince = time(nullptr);
            return; // reevaluate the earlier pack on the next bounded tick
        }
        if (!approach.empty() && !blocker && Dispatch(ai, approach))
        {
            ownedMovement.insert(bot->GetObjectGuid()); routeFailures = 0; return;
        }
        if (++routeFailures >= MaxRouteFailures) Block(ai, "no safe approach to the intended pack");
        return;
    }
    if (!route.empty() && !FirstDanger(bot, route, units, party, nullptr, PartyBuffer) &&
        Dispatch(ai, route))
    {
        visited.push_back(route.back()); ownedMovement.insert(bot->GetObjectGuid()); routeFailures = 0;
        Status(ai, objectiveEntry ? "Advancing toward boss objective." : "Exploring reachable route.");
        return;
    }
    if (++routeFailures >= MaxRouteFailures || visited.size() >= MaxFrontiers)
        Block(ai, "no safe onward path; a door, branch, floor change, or unconfigured objective may need guidance");
}
#else
// The new mode is intentionally Classic-only.
bool DungeonRun::HandleCommand(PlayerbotAI*, Player&, const std::string&) { return false; }
void DungeonRun::ManualOrder(PlayerbotAI*, Player&, const std::string&) {}
void DungeonRun::Update(PlayerbotAI*) {}
bool DungeonRun::ControlsMovement(PlayerbotAI*) { return false; }
bool DungeonRun::AllowAction(PlayerbotAI*, ai::Action*) { return true; }
bool DungeonRun::AllowAttack(PlayerbotAI*, Unit*) { return true; }
bool DungeonRun::AllowPull(PlayerbotAI*, Unit*) { return true; }
bool DungeonRun::AllowSpell(PlayerbotAI*, uint32, Unit*, const ai::WorldPosition*) { return true; }
bool DungeonRun::NeedsHealerDrink(PlayerbotAI*) { return false; }
ObjectGuid DungeonRun::AssistTarget(PlayerbotAI*) { return {}; }
#endif
