#pragma once


namespace RE {
    class Actor;
}

// Resolves the movement type forms and installs the dual-cast movement type swap
// (movement type replacement + velocity/delta roots). Called once at kDataLoaded.
void InstallMovementTypeReplacement();

// Marks an actor as swim-drained (insufficient stamina while swimming). While drained, the swim
// movement type is swapped to the drained variant in SetMaximumMovementSpeed_Hook and stamina
// regen is blocked by the caller. Backed by a pointer set; main-thread only.
void SetActorSwimDrained(RE::Actor* a_actor, bool a_drained);