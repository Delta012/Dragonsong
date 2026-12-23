#pragma once


namespace RE {
    class Actor;
}

void InstallMovementTypeReplacement();

// Sets a flag read by SetMaximumMovementSpeed_Hook (swaps swim type) and the stamina-regen
// caller (blocks regen). Main-thread only: the backing pointer set has no synchronization.
void SetActorSwimDrained(RE::Actor* a_actor, bool a_drained);