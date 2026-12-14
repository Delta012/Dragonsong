#pragma once

// Installs the magicka hook: when an actor's Magicka is depleted, pauses regeneration for
// fMagickaRegenDelayMax seconds and blinks the player's magicka HUD meter. Called once at kDataLoaded.
void InstallAttributesManagement();