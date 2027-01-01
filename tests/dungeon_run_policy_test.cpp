#include "playerbot/DungeonRunPolicy.h"
#include "playerbot/strategy/actions/DungeonPositioningSafety.h"
#include <cassert>
#include <iostream>
using namespace DungeonRunPolicy;
using namespace ai::DungeonPositioningSafety;
int main()
{
    assert(!ManaReady(0, 1000, DefaultMana));
    assert(!ManaReady(799, 1000, 80));
    assert(ManaReady(800, 1000, 80));
    assert(ManaReady(1000, 1000, 100));
    assert(!ManaReady(0, 0, 80));
    assert(!ManaReady(999, 1000, 100));
    assert(CanAdvance(true, true, false, true, true, true, false));
    assert(!CanAdvance(true, false, false, true, true, true, false));
    assert(!CanAdvance(true, true, false, true, true, false, false));
    assert(!CanAdvance(false, true, false, true, true, true, false));
    assert(!CanAdvance(true, true, false, false, true, true, false));
    assert(!CanAdvance(true, true, true, true, true, true, false));
    assert(!CanAdvance(true, true, false, true, true, true, true));
    assert(!AllowProactiveAttack(true, false, false, true));
    assert(!AllowProactiveAttack(true, false, true, false));
    assert(AllowProactiveAttack(true, false, true, true));
    assert(AllowProactiveAttack(true, true, false, false));
    assert(AllowProactiveAttack(false, false, false, false));
    assert(!ObjectiveComplete(false, false, true, false));
    assert(!ObjectiveComplete(true, false, true, false));
    assert(!ObjectiveComplete(true, true, false, false)); // disappearance or obstruction
    assert(!ObjectiveComplete(true, true, true, true));
    assert(ObjectiveComplete(true, true, true, false));
    bool escape = false;
    auto visible = [](Point){ return true; };
    // Entire route corridor, not endpoints: follower buffer catches a
    // creature that the tank alone would safely pass.
    assert(!SegmentUnsafe({0,0,0},{12,0,0},{6,8,0},4,escape,visible));
    escape = false;
    assert(SegmentUnsafe({0,0,0},{12,0,0},{6,8,0},4+PartyBuffer,escape,visible));
    escape = false;
    assert(SegmentUnsafe({0,0,0},{12,0,0},{6,0,0},2,escape,visible));
    escape = false;
    assert(!SegmentUnsafe({0,0,0},{12,0,0},{6,0,25},9,escape,visible));
    escape = false;
    assert(!SegmentUnsafe({0,0,0},{12,0,0},{6,0,0},2,escape,[](Point){return false;}));
    std::cout << "Dungeon-run policy and corridor tests passed\n";
}
