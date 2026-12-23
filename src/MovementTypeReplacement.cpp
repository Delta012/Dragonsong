#include <unordered_set>

#include "MovementTypeReplacement.h"
#include "DetourUtil.h"

// wingdi.h #defines GetObject as a GDI macro, which would silently rename
// BGSDefaultObjectManager::GetObject at every call site; undefine it.
#undef GetObject

// Resolved by plugin name + in-plugin object ID, never a full form ID: the
// load-order index in front of an object ID is not fixed and must not be hard-coded.
constexpr std::string_view kBaseModName{ "Skyrim.esm" };
constexpr RE::FormID kBaseLocalFormID{ 0x069CDC };         // NPC_MagicCasting_MT
constexpr std::string_view kDualCastModName{ "Dragonsong.esp" };
constexpr RE::FormID kDualCastLocalFormID{ 0x06C304 };     // NPC_MagicDualCasting_MT

struct MovementTypeCache {
    RE::BGSMovementType* base{ nullptr };
    RE::BGSMovementType* dualCast{ nullptr };
    [[nodiscard]] constexpr bool Ready() const noexcept { return base != nullptr && dualCast != nullptr; }
};

// Written once on the main thread at kDataLoaded; read later by the swap.
MovementTypeCache g_movementTypes;

RE::BGSMovementType* LookupMovementType(RE::TESDataHandler* dataHandler, std::string_view modName, RE::FormID formId) noexcept
{
    RE::BGSMovementType* form{ dataHandler->LookupForm<RE::BGSMovementType>(formId, modName) };
    if (!form) {
        logger::error("Dragonsong: {} 0x{:06X} missing or not a Movement Type; movement type swap disabled.", modName, formId);
    }
    return form;
}

void ResolveMovementTypes() noexcept
{
    auto* dataHandler{ RE::TESDataHandler::GetSingleton() };
    if (!dataHandler) {
        logger::error("Dragonsong: TESDataHandler unavailable; movement type swap disabled.");
        return;
    }

    g_movementTypes.base = LookupMovementType(dataHandler, kBaseModName, kBaseLocalFormID);
    if (!g_movementTypes.base) {
        return;
    }

    g_movementTypes.dualCast = LookupMovementType(dataHandler, kDualCastModName, kDualCastLocalFormID);
    if (!g_movementTypes.dualCast) {
        return;
    }

    logger::info("Dragonsong: movement types resolved: {} 0x{:06X} -> {} 0x{:06X}.", kBaseModName, kBaseLocalFormID, kDualCastModName, kDualCastLocalFormID);
}

struct SwimMovementTypes {
    RE::BGSMovementType* swim{ nullptr };
    RE::BGSMovementType* swimArgonian{ nullptr };
    RE::BGSMovementType* swimDrained{ nullptr };
    RE::BGSMovementType* swimArgonianDrained{ nullptr };
    [[nodiscard]] constexpr bool Ready() const noexcept
    {
        return swim != nullptr && swimArgonian != nullptr && swimDrained != nullptr && swimArgonianDrained != nullptr;
    }
};
SwimMovementTypes g_swimTypes;

void ResolveSwimMovementTypes() noexcept
{
    g_swimTypes.swim = RE::TESForm::LookupByEditorID<RE::BGSMovementType>("NPC_Swimming_MT");
    g_swimTypes.swimArgonian = RE::TESForm::LookupByEditorID<RE::BGSMovementType>("NPC_SwimmingArgonian_MT");
    g_swimTypes.swimDrained = RE::TESForm::LookupByEditorID<RE::BGSMovementType>("NPC_SwimmingDrained_MT");
    g_swimTypes.swimArgonianDrained = RE::TESForm::LookupByEditorID<RE::BGSMovementType>("NPC_SwimmingArgonianDrained_MT");
    if (!g_swimTypes.Ready()) {
        logger::error("Dragonsong: swim movement types missing (swim={} argonian={} drained={} argonianDrained={}); swim drained swap disabled.",
            static_cast<bool>(g_swimTypes.swim), static_cast<bool>(g_swimTypes.swimArgonian),
            static_cast<bool>(g_swimTypes.swimDrained), static_cast<bool>(g_swimTypes.swimArgonianDrained));
    } else {
        logger::info("Dragonsong: swim movement types resolved; drained swap enabled.");
    }
}

// Actors currently swim-drained; only touched from the main thread.
std::unordered_set<RE::Actor*> g_swimDrained;

void SetActorSwimDrained(RE::Actor* a_actor, bool a_drained)
{
    if (!a_actor) {
        return;
    }
    if (a_drained) {
        g_swimDrained.insert(a_actor);
    } else {
        g_swimDrained.erase(a_actor);
    }
}

constexpr bool kPlayerOnly{ false };

[[nodiscard]] bool ShouldSwapActor(RE::Actor* actor) noexcept
{
    if constexpr (kPlayerOnly) {
        return actor == RE::PlayerCharacter::GetSingleton();
    } else {
        (void) actor;
        return true;
    }
}

// Actors currently dual casting (and thus rooted); only touched from the main-thread hook.
std::unordered_set<RE::Actor*> g_activeSwaps;

enum class SwapTransition { None, Start, End };

SwapTransition UpdateSwapState(RE::Actor* actor, bool swapNow)
{
    if (swapNow) {
        return g_activeSwaps.insert(actor).second ? SwapTransition::Start : SwapTransition::None;
    }
    return g_activeSwaps.erase(actor) > 0 ? SwapTransition::End : SwapTransition::None;
}

using SetLinearVelocityImplFn = void (*)(RE::bhkCharProxyController*, const RE::hkVector4&);
SetLinearVelocityImplFn g_originalSetLinearVelocityImpl{ nullptr };

RE::Actor* FindSwappedActorForCharCtrl(RE::bhkCharProxyController* charCtrl) noexcept
{
    for (RE::Actor* actor : g_activeSwaps) {
        if (actor->GetCharController() == charCtrl) {
            return actor;
        }
    }
    return nullptr;
}

void SetLinearVelocityImpl_Hook(RE::bhkCharProxyController* self, const RE::hkVector4& velocity)
{
    if (FindSwappedActorForCharCtrl(self)) {
        g_originalSetLinearVelocityImpl(self, RE::hkVector4{ 0.0f });
    } else {
        g_originalSetLinearVelocityImpl(self, velocity);
    }
}

void InstallVelSetterHook()
{
    REL::Relocation velSetterVtable{ RE::VTABLE_bhkCharProxyController[1] };
    g_originalSetLinearVelocityImpl = reinterpret_cast<SetLinearVelocityImplFn>(velSetterVtable.write_vfunc(7, &SetLinearVelocityImpl_Hook));
    logger::info("Dragonsong: velocity root hook installed.");
}

using UpdateMovementFn = RE::bhkCharacterController* (*)(RE::Actor*, float, const RE::NiPoint3&);
UpdateMovementFn g_originalUpdateMovement{ nullptr };

constexpr float kRootFactor{ 0.0f };

// Clear the locomotion bits and movement speed the animation graph samples, so it plays idle
// instead of cycling walk/run while the body is rooted. The movement system re-sets these from
// input each frame, so clearing them here each frame wins.
void ClearLegAnimationState(RE::Actor* actor) noexcept
{
    RE::ActorState* state{ actor->AsActorState() };
    state->actorState1.movingBack = 0;
    state->actorState1.movingForward = 0;
    state->actorState1.movingRight = 0;
    state->actorState1.movingLeft = 0;
    state->actorState1.walking = 0;
    state->actorState1.running = 0;
    state->actorState1.sprinting = 0;
    if (auto* mh{ actor->GetMiddleHighProcess() }) {
        mh->currentMovementSpeed = 0.0f;
    }
}

// Roots the horizontal delta only; z is untouched, so gravity and vertical motion still work.
RE::bhkCharacterController* UpdateMovement_Hook(RE::Actor* actor, float deltaTime, const RE::NiPoint3& delta)
{
    RE::NiPoint3 scaled{ delta };
    if (g_movementTypes.Ready() && actor->IsDualCasting()) {
        scaled.x *= kRootFactor;
        scaled.y *= kRootFactor;
        ClearLegAnimationState(actor);
    }
    return g_originalUpdateMovement(actor, deltaTime, scaled);
}

// The movement function is inherited (not overridden), so both vtables get the same hook and original.
void InstallUpdateMovementHook()
{
    REL::Relocation charVtable{ RE::VTABLE_Character[0] };
    g_originalUpdateMovement = reinterpret_cast<UpdateMovementFn>(charVtable.write_vfunc(0x0C8, &UpdateMovement_Hook));
    REL::Relocation playerVtable{ RE::VTABLE_PlayerCharacter[0] };
    playerVtable.write_vfunc(0x0C8, &UpdateMovement_Hook);
    logger::info("Dragonsong: movement delta root hook installed.");
}

// Actor::SetMaximumMovementSpeed is not declared in CommonLibSSE, so the signature below is manual.
constexpr std::uint16_t kSetMaximumMovementSpeedId{ 37943 };
using SetMaximumMovementSpeedFn = bool (*)(RE::Actor*, RE::BGSMovementType*, void*);
SetMaximumMovementSpeedFn g_originalSetMaximumMovementSpeed{ nullptr };

constexpr std::uint16_t kStopMovementId{ 37818 };
using StopMovementFn = void (*)(RE::Actor*);
StopMovementFn g_stopMovement{ nullptr };

// The final point where the movement type form is applied and arrives as a parameter, so the
// swap is a single argument substitution. The library offers no event or API for choosing the
// movement type.
bool SetMaximumMovementSpeed_Hook(RE::Actor* actor, RE::BGSMovementType* form, void* out)
{
    // IsDualCasting reads the game's own state, so scrolls, staffs and shouts are treated exactly as the game treats them.
    const bool isDualCasting{ actor->IsDualCasting() };
    if (form == g_movementTypes.base && isDualCasting) {
        form = g_movementTypes.dualCast;
    }

    if (g_swimTypes.Ready() && g_swimDrained.count(actor) != 0) {
        if (form == g_swimTypes.swim) {
            form = g_swimTypes.swimDrained;
        } else if (form == g_swimTypes.swimArgonian) {
            form = g_swimTypes.swimArgonianDrained;
        }
    }

    // Gated on IsDualCasting (not the form), so it does not depend on which form the game passed this call.
    const bool rootActive{ g_movementTypes.Ready() && ShouldSwapActor(actor) && isDualCasting };
    const SwapTransition transition{ UpdateSwapState(actor, rootActive) };

    const bool result{ g_originalSetMaximumMovementSpeed(actor, form, out) };

    // The zero speeds only cap NEW movement, so an already-moving actor keeps coasting;
    // StopMovement (once, at the start) halts it and the per-frame zeroing below holds the
    // velocity at zero for the duration of the cast.
    if (transition == SwapTransition::Start && g_stopMovement) {
        g_stopMovement(actor);
    }

    if (rootActive) {
        if (auto* charCtrl{ actor->GetCharController() }) {
            charCtrl->SetLinearVelocityImpl(RE::hkVector4{ 0.0f });
        }
    }

    return result;
}

void InstallSwapHook() noexcept
{
    if (const auto stopMovement{ REL::RelocationID{ kStopMovementId, kStopMovementId }.address() }; stopMovement != 0) {
        g_stopMovement = reinterpret_cast<StopMovementFn>(static_cast<std::uintptr_t>(stopMovement));
    } else {
        logger::error("Dragonsong: Address Library id {} not found; moving actors will not be rooted at swap start.", kStopMovementId);
    }

    const auto setMaxTarget{ REL::RelocationID{ kSetMaximumMovementSpeedId, kSetMaximumMovementSpeedId }.address() };
    if (setMaxTarget == 0) {
        logger::error("Dragonsong: Address Library id {} not found for this game version; movement type swap disabled.", kSetMaximumMovementSpeedId);
        return;
    }

    if (!InstallDetour(setMaxTarget, &SetMaximumMovementSpeed_Hook, g_originalSetMaximumMovementSpeed)) {
        logger::error("Dragonsong: failed to install the SetMaximumMovementSpeed detour; movement type swap disabled.");
        return;
    }

    logger::info("Dragonsong: movement type swap hook installed.");
}

void InstallMovementTypeReplacement()
{
    ResolveMovementTypes();
    ResolveSwimMovementTypes();
    // The swap hook carries the dual-cast swap and the swim drained swap, so install it when
    // either is resolvable.
    if (g_movementTypes.Ready() || g_swimTypes.Ready()) {
        InstallSwapHook();
    }
    if (g_movementTypes.Ready()) {
        InstallVelSetterHook();
    }
    InstallUpdateMovementHook();
}